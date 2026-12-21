// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/benchmark/stick_performance_probe.hpp"
#include "infrastructure/benchmark/stick_surface_check.hpp"
#include "infrastructure/benchmark/stick_write_probe.hpp"
#include "infrastructure/local/stick_performance_history.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::benchmark;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &path, std::size_t bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    std::string chunk(bytes, 'x');
    out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
}

// What a probe's onProgress said, for the checks a counted bar needs
// (#58): one total for the run, a count that only grows and ends on it,
// and the steps in the order the probe takes them.
struct ProgressLog
{
    std::vector<storageprobe::ProbeStep> steps;  // each step once, in order
    std::vector<std::uint64_t> done;
    std::uint64_t total = 0;
    bool totalChanged = false;

    storageprobe::ProbeProgress callback()
    {
        return [this](storageprobe::ProbeStep step, std::uint64_t d, std::uint64_t t) {
            if (steps.empty() || steps.back() != step) {
                steps.push_back(step);
            }
            if (!done.empty() && t != total) {
                totalChanged = true;
            }
            total = t;
            done.push_back(d);
        };
    }

    void verify(std::uint64_t expectedTotal, const std::vector<storageprobe::ProbeStep> &expectedSteps) const
    {
        assert(!done.empty());
        assert(!totalChanged);
        assert(total == expectedTotal);
        assert(done.front() == 0);
        for (std::size_t i = 1; i < done.size(); ++i) {
            assert(done[i] >= done[i - 1]);
        }
        assert(done.back() == total);
        assert(steps == expectedSteps);
    }
};

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_stick_performance_probe_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // Case 1: all three read measurements come back from real files, with
    // the counts they were given.
    {
        std::vector<std::string> audio, small;
        for (int i = 0; i < 3; ++i) {
            fs::path p = root / ("audio-" + std::to_string(i) + ".mp3");
            writeFile(p, 256 * 1024);
            audio.push_back(seabass::pathToUtf8(p));
        }
        for (int i = 0; i < 20; ++i) {
            fs::path p = root / "anlz" / std::to_string(i) / "ANLZ0000.DAT";
            writeFile(p, 8 * 1024);
            small.push_back(seabass::pathToUtf8(p));
        }
        fs::path db = root / "export.pdb";
        writeFile(db, 64 * 1024);

        ProbeOptions options;
        options.randomReads = 40;
        ProgressLog progress;
        options.onProgress = progress.callback();
        auto m = StickPerformanceProbe::run(audio, small, {seabass::pathToUtf8(db)}, seabass::application::CancellationToken::none(),
                                            options);
        // One unit per file streamed, per random read, per small file.
        progress.verify(3 + 40 + 20, {storageprobe::ProbeStep::Streaming, storageprobe::ProbeStep::RandomReads,
                                      storageprobe::ProbeStep::SmallFiles});
        assert(progress.done.size() > 3 + 40 + 20);  // a report per unit, not a jump at the end
        assert(m.streamingBytesPerSecond > 0.0);
        assert(m.randomReads == 40);
        assert(m.randomReadMedianMs > 0.0);
        assert(m.randomReadP95Ms >= m.randomReadMedianMs);
        assert(m.smallFilesRead == 20);
        assert(m.smallFileMedianMs > 0.0);
        assert(m.smallFileOpensPerSecond > 0.0);
        assert(m.catalogBytes == 64 * 1024);
        std::cout << "case 1 (real files measured on all three dimensions) OK\n";
    }

    // Case 2: missing files are skipped, never fatal; nothing at all
    // measures as zero, never as an error.
    {
        fs::path audio = root / "present.mp3";
        writeFile(audio, 64 * 1024);
        auto m = StickPerformanceProbe::run({seabass::pathToUtf8(root / "missing.mp3"), seabass::pathToUtf8(audio)},
                                            {seabass::pathToUtf8(root / "missing.DAT")}, {seabass::pathToUtf8(root / "missing.pdb")});
        assert(m.streamingBytesPerSecond > 0.0);
        assert(m.smallFilesRead == 0 && m.smallFileOpensPerSecond == 0.0);
        assert(m.catalogBytes == 0);
        auto none = StickPerformanceProbe::run({}, {}, {});
        assert(none.streamingBytesPerSecond == 0.0 && none.randomReads == 0 && none.smallFilesRead == 0);
        std::cout << "case 2 (missing files skipped, empty input is zero) OK\n";
    }

    // Case 3: a file too small for random reads is left out of that
    // measurement but still streamed.
    {
        fs::path tiny = root / "tiny.mp3";
        writeFile(tiny, 4096);
        ProbeOptions options;
        ProgressLog progress;
        options.onProgress = progress.callback();
        auto m = StickPerformanceProbe::run({seabass::pathToUtf8(tiny)}, {}, {}, seabass::application::CancellationToken::none(),
                                            options);
        assert(m.streamingBytesPerSecond > 0.0);
        assert(m.randomReads == 0);
        // The random reads' units are passed over at once, so the bar
        // still ends on its total.
        progress.verify(1 + 300, {storageprobe::ProbeStep::Streaming, storageprobe::ProbeStep::RandomReads,
                                  storageprobe::ProbeStep::SmallFiles});
        std::cout << "case 3 (tiny file streams, no random reads) OK\n";
    }

    // Case 4: the write test writes into its own hidden folder and leaves
    // nothing behind, and reports what it wrote.
    {
        fs::path stick = root / "stick";
        fs::create_directories(stick / "PIONEER");
        WriteProbeOptions options;
        options.streamingFiles = 1;
        options.streamingBytesPerFile = 2 * 1024 * 1024;
        options.smallFiles = 10;
        options.inPlaceUpdates = 10;
        options.inPlaceFileBytes = 256 * 1024;
        options.minimumFreeBytes = 1;
        ProgressLog progress;
        options.onProgress = progress.callback();
        auto m = StickWriteProbe::run(seabass::pathToUtf8(stick), seabass::application::CancellationToken::none(), options);
        // Two MiB streamed, ten small files, the in-place file's one
        // (partial) MiB of fill and its ten updates.
        progress.verify(2 + 10 + 1 + 10, {storageprobe::ProbeStep::StreamingWrite, storageprobe::ProbeStep::SmallFileWrites,
                                          storageprobe::ProbeStep::InPlaceUpdates});
        assert(m.streamingWriteBytesPerSecond > 0.0);
        assert(m.smallFilesWritten == 10);
        assert(m.smallFileWriteMedianMs > 0.0 && m.smallFileWritesPerSecond > 0.0);
        assert(m.inPlaceUpdates == 10);
        assert(m.inPlaceUpdateMedianMs > 0.0);
        assert(m.bytesWritten >= 2 * 1024 * 1024 + 10 * 16 * 1024 + 256 * 1024 + 10 * 4096);
        assert(!fs::exists(stick / StickWriteProbe::kScratchFolderName));
        assert(fs::exists(stick / "PIONEER"));
        std::cout << "case 4 (write test measures and cleans up) OK\n";
    }

    // Case 5: a cancelled write test unwinds and still cleans up; a
    // missing root refuses.
    {
        fs::path stick = root / "stick2";
        fs::create_directories(stick);
        seabass::application::CancellationToken cancel;
        cancel.cancel();
        bool thrown = false;
        try {
            StickWriteProbe::run(seabass::pathToUtf8(stick), cancel);
        } catch (const seabass::application::OperationCancelled &) {
            thrown = true;
        }
        assert(thrown);
        assert(!fs::exists(stick / StickWriteProbe::kScratchFolderName));

        bool refused = false;
        try {
            StickWriteProbe::run(seabass::pathToUtf8(root / "does-not-exist"));
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused);
        std::cout << "case 5 (cancelled write test cleans up; missing root refused) OK\n";
    }

    // Case 6: asked to keep its files, the write test leaves them for the
    // read probe (a blank stick has nothing else to read), and
    // removeScratch() takes them away afterwards.
    {
        fs::path stick = root / "blank";
        fs::create_directories(stick);
        WriteProbeOptions options;
        options.streamingFiles = 2;
        options.streamingBytesPerFile = 256 * 1024;
        options.smallFiles = 8;
        options.inPlaceUpdates = 4;
        options.inPlaceFileBytes = 64 * 1024;
        options.minimumFreeBytes = 1;
        ScratchFiles files;
        auto w = StickWriteProbe::run(seabass::pathToUtf8(stick), seabass::application::CancellationToken::none(), options, &files);
        assert(w.smallFilesWritten == 8);
        assert(files.streamFiles.size() == 2);
        assert(files.smallFiles.size() == 8);
        assert(fs::exists(files.folder));
        for (const auto &f : files.streamFiles) {
            assert(fs::file_size(f) == 256 * 1024);
        }
        ProbeOptions readOptions;
        readOptions.randomReads = 20;
        auto m = StickPerformanceProbe::run(files.streamFiles, files.smallFiles, {},
                                            seabass::application::CancellationToken::none(), readOptions);
        assert(m.streamingBytesPerSecond > 0.0);
        assert(m.randomReads == 20);
        assert(m.smallFilesRead == 8);
        StickWriteProbe::removeScratch(seabass::pathToUtf8(stick));
        assert(!fs::exists(stick / StickWriteProbe::kScratchFolderName));
        std::cout << "case 6 (kept scratch files are readable, then removed) OK\n";
    }

    // Case 7: outliers are counted against the median, and only once
    // there are enough values for a median to mean something.
    {
        assert(storageprobe::outlierCount({1.0, 1.1, 0.9, 1.0, 1.2, 9.0, 1.0, 40.0}) == 2);
        assert(storageprobe::outlierCount({1.0, 1.0, 1.0, 1.0}) == 0);
        assert(storageprobe::outlierCount({1.0, 100.0, 100.0}) == 0);
        assert(storageprobe::outlierCount({}) == 0);
        std::cout << "case 7 (outlier count) OK\n";
    }

    // Case 8: the surface check reads every file, counts what it read,
    // reports progress, and flags a truncated file as unreadable.
    {
        fs::path stick = root / "surface";
        writeFile(stick / "Contents" / "a.mp3", 2 * 1024 * 1024);
        writeFile(stick / "Contents" / "b.mp3", 3 * 1024 * 1024);
        writeFile(stick / "PIONEER" / "USBANLZ" / "x" / "ANLZ0000.DAT", 8 * 1024);
        writeFile(stick / ".hidden" / "note.txt", 100);
        int progressCalls = 0;
        std::uint64_t lastTotal = 0;
        auto check = StickSurfaceCheck::run(seabass::pathToUtf8(stick), [&](std::uint64_t, std::uint64_t total, std::uint64_t, std::uint64_t) {
            ++progressCalls;
            lastTotal = total;
        });
        assert(check.filesRead == 4);
        assert(check.bytesRead == 5 * 1024 * 1024 + 8 * 1024 + 100);
        assert(lastTotal == check.bytesRead);
        assert(progressCalls == 4);
        assert(check.medianBytesPerSecond > 0.0);
        assert(check.unreadable.empty());
        assert(check.unopenable.empty());
        assert(check.seconds >= 0.0);

#if !defined(_WIN32)
        // A file that cannot be opened is skipped and reported apart from
        // media failures: nothing was read, so nothing is known about
        // the flash under it. (Root can open anything; skip there.)
        if (::geteuid() != 0) {
            fs::path locked = stick / "Contents" / "locked.mp3";
            writeFile(locked, 4096);
            fs::permissions(locked, fs::perms::none);
            auto again = StickSurfaceCheck::run(seabass::pathToUtf8(stick));
            fs::permissions(locked, fs::perms::owner_all);
            assert(again.unopenable.size() == 1 && again.unopenable[0] == seabass::pathToUtf8(locked));
            assert(again.unreadable.empty());
            auto wear = seabass::domain::assessWear(again, seabass::domain::StickPerformanceMeasurement{});
            // Not Failing: a file that could not be opened is not a media
            // failure. Not pinned to Healthy, because Watch is a throughput
            // judgement over a 5 MB scratch tree and a loaded machine
            // (ctest -j8 with three suites building) made one file read ten
            // times slower than the median twice in one afternoon; that is
            // the machine, not the code under test.
            assert(wear.state != seabass::domain::WearState::Failing);
            assert(wear.state != seabass::domain::WearState::Unknown);
            assert(wear.summary.find("could not be opened") != std::string::npos);
        }
#endif

        // A file whose directory size claims more than it delivers is
        // what a failing read looks like to a backup; simulated with a
        // file that shrinks between the walk and the read. Achieved by
        // a symlink to a shorter file under the name of a longer one is
        // not portable, so the check's own truncation rule is exercised
        // through the domain instead (see stick_performance_test).
        bool cancelledThrown = false;
        seabass::application::CancellationToken cancel;
        cancel.cancel();
        try {
            StickSurfaceCheck::run(seabass::pathToUtf8(stick), {}, cancel);
        } catch (const seabass::application::OperationCancelled &) {
            cancelledThrown = true;
        }
        assert(cancelledThrown);
        std::cout << "case 8 (surface check reads everything, reports, cancels) OK\n";
    }

    // Case 9: the local history round-trips, keeps sticks apart, caps at
    // twenty per stick, and takes a wear state onto the newest record.
    {
        using seabass::infrastructure::local::StickPerformanceHistory;
        using seabass::infrastructure::local::StickPerformanceRecord;
        fs::path file = root / "history" / "stick-performance-history.tsv";
        StickPerformanceHistory history(file);
        assert(history.forStick("A").empty());
        for (int i = 0; i < 25; ++i) {
            StickPerformanceRecord r;
            r.measuredAtUtc = "2026-09-" + std::string(i < 9 ? "0" : "") + std::to_string(i + 1) + "T10:00:00Z";
            r.stickIdentifier = "A";
            r.stickLabel = "Tab\tin label";
            r.score = 50 + i;
            r.streamingBytesPerSecond = 40e6;
            r.randomReadMedianMs = 1.1;
            r.smallFileMedianMs = 1.2;
            r.outliers = i % 3;
            r.usbSpeedMbps = 480.0;
            history.append(r);
        }
        StickPerformanceRecord other;
        other.measuredAtUtc = "2026-09-11T11:00:00Z";
        other.stickIdentifier = "B";
        other.stickLabel = "RV2";
        other.score = 32;
        history.append(other);

        auto a = history.forStick("A");
        assert(a.size() == StickPerformanceHistory::kKeepPerStick);
        assert(a.front().score == 55);  // the five oldest dropped
        assert(a.back().score == 74);
        assert(a.back().stickLabel == "Tab in label");
        assert(a.back().randomReadMedianMs > 1.09 && a.back().randomReadMedianMs < 1.11);
        assert(a.back().wearState.empty());
        assert(a.back().usbSpeedMbps == 480.0);
        assert(history.forStick("B").size() == 1);

        history.setLatestWearState("A", "watch");
        StickPerformanceHistory reopened(file);
        auto again = reopened.forStick("A");
        assert(again.back().wearState == "watch");
        assert(again[again.size() - 2].wearState.empty());
        assert(reopened.forStick("B").front().wearState.empty());
        std::cout << "case 9 (local history round trip, cap, wear state) OK\n";
    }

    // Case 10: a stick labelled with a space was recorded as
    // "<label>-<size>" before Linux found its filesystem UUID. Its
    // history moves to the new identifier once, the cap still holds, and
    // no other stick is touched.
    {
        using seabass::infrastructure::local::StickPerformanceHistory;
        using seabass::infrastructure::local::StickPerformanceRecord;
        fs::path file = root / "history-legacy" / "stick-performance-history.tsv";
        StickPerformanceHistory history(file);
        auto record = [](const std::string &id, int day, int score) {
            StickPerformanceRecord r;
            r.measuredAtUtc = "2026-08-" + std::string(day < 10 ? "0" : "") + std::to_string(day) + "T10:00:00Z";
            r.stickIdentifier = id;
            r.stickLabel = "Stick 1";
            r.score = score;
            return r;
        };
        for (int i = 0; i < 15; ++i) {
            history.append(record("Stick 1-1000", i + 1, 60 + i));
        }
        history.append(record("RV2-5000", 16, 40));
        for (int i = 0; i < 10; ++i) {
            history.append(record("ABCD-1234", 17 + i, 80 + i));
        }

        history.adoptLegacyRecords("Stick 1-1000", "ABCD-1234");
        StickPerformanceHistory reopened(file);
        auto adopted = reopened.forStick("ABCD-1234");
        std::cout << "case 10: " << adopted.size() << " records under the new identifier, "
                  << reopened.forStick("Stick 1-1000").size() << " left under the old\n";
        assert(adopted.size() == StickPerformanceHistory::kKeepPerStick);
        assert(adopted.front().score == 65);  // oldest five of the 25 dropped
        assert(adopted.back().score == 89);
        assert(reopened.forStick("Stick 1-1000").empty());
        assert(reopened.forStick("RV2-5000").size() == 1);

        // Nothing to adopt, or no identifier: nothing changes.
        reopened.adoptLegacyRecords("Stick 1-1000", "ABCD-1234");
        reopened.adoptLegacyRecords("", "ABCD-1234");
        reopened.adoptLegacyRecords("RV2-5000", "");
        assert(reopened.forStick("ABCD-1234").size() == StickPerformanceHistory::kKeepPerStick);
        assert(reopened.forStick("RV2-5000").size() == 1);
        std::cout << "case 10 (history recorded under the legacy identifier is adopted) OK\n";
    }

    // Case 11 (#352): the port column. A file written before it (ten columns, or nine from before the link
    // speed) is read with no port and keeps every line when rewritten; a line with the column still reads, in
    // the way the builds that know nothing of it read, by the first ten columns, with the same numbers.
    {
        using seabass::infrastructure::local::StickPerformanceHistory;
        using seabass::infrastructure::local::StickPerformanceRecord;
        fs::path file = root / "history-port" / "stick-performance-history.tsv";
        fs::create_directories(file.parent_path());
        {
            std::ofstream out(file);
            out << "# Seabass stick performance history: measured-at, stick id, label, score, streaming B/s, random read ms, "
                   "small file ms, tail outliers, wear state, usb link mbps\n"
                << "2026-08-01T10:00:00Z\tP\tPORTED\t70\t40000000\t1.1\t1.2\t0\thealthy\t480\n"
                ;
        }
        {
            std::ofstream out(file, std::ios::app);
            out << "2026-08-02T10:00:00Z\tP\tPORTED\t71\t41000000\t1.1\t1.2\t1\n";  // nine columns, before the link was kept
        }
        StickPerformanceHistory history(file);
        auto before = history.forStick("P");
        assert(before.size() == 2 && before[0].port.empty() && before[1].port.empty() && before[0].usbSpeedMbps == 480.0);
        StickPerformanceRecord fresh;
        fresh.measuredAtUtc = "2026-08-03T10:00:00Z";
        fresh.stickIdentifier = "P";
        fresh.stickLabel = "PORTED";
        fresh.score = 72;
        fresh.streamingBytesPerSecond = 42e6;
        fresh.usbSpeedMbps = 5000.0;
        fresh.port = "2-1.3";
        history.append(fresh);
        StickPerformanceHistory reopened(file);
        auto after = reopened.forStick("P");
        assert(after.size() == 3 && after[0].port.empty() && after[1].port.empty() && after[2].port == "2-1.3");
        assert(after[0].score == 70 && after[1].score == 71 && after[0].usbSpeedMbps == 480.0 && "the old lines are kept whole");

        // What the builds before the column do with this file: the first ten columns, as they always read them.
        std::ifstream in(file);
        std::string line;
        int accepted = 0;
        std::vector<int> scores;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::vector<std::string> fields;
            std::string cell;
            std::istringstream lineStream(line);
            while (std::getline(lineStream, cell, '\t')) {
                fields.push_back(cell);
            }
            if (fields.size() < 8) {
                continue;
            }
            ++accepted;
            scores.push_back(std::stoi(fields[3]));
            if (fields.size() > 9 && !fields[9].empty()) {
                (void)std::stod(fields[9]);
            }
        }
        assert(accepted == 3 && scores == (std::vector<int>{70, 71, 72}) && "a build without the column loses no line");
        std::cout << "case 11 (the port column: old files read, old readers keep every line) OK\n";
    }

    fs::remove_all(root);
    std::cout << "All stick_performance_probe tests passed.\n";
    return 0;
}
