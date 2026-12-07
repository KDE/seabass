// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// How long a Metadata Backup run takes to keep the beat grids and
// waveforms of a big stick (#149), how much memory and disk it costs. Not
// a test: built beside them, run by hand.
//
//   metadata_analysis_backup_benchmark <tests/fixtures/anonymized_library> <work folder on disk> [tracks]
//
// Makes a stick of `tracks` (5,000) synthetic rekordbox tracks in the work
// folder, each a six-minute track's .DAT, .EXT and .2EX built by
// buildAnlzFiles() from a waveform of its own (so no two tracks share a
// part, as on a real stick), each named by an export.pdb row and a
// OneLibrary row (one record each, the files shared), and adds the
// anonymised library's Engine rows. Then times, on a fresh store and again
// with nothing changed, what the GUI runs: the scan's count of analyses to
// keep, the Save's rowIdsFor() and backUpAnalyses(), and prints the store's
// size and the process's peak memory. The work folder is never the
// system's temporary folder: that may be RAM.

#include <sys/resource.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/scan_library.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"

using namespace seabass;
namespace fs = std::filesystem;
namespace local = infrastructure::local;

namespace
{

long peakKb()
{
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return usage.ru_maxrss;
}

std::uint64_t bytesUnder(const fs::path &dir, int *files = nullptr)
{
    std::uint64_t total = 0;
    int n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            total += it->file_size(ec);
            ++n;
        }
    }
    if (files) {
        *files = n;
    }
    return total;
}

double seconds(std::chrono::steady_clock::time_point since)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: metadata_analysis_backup_benchmark <anonymized_library> <work folder> [tracks]\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path work = pathFromUtf8(argv[2]);
    const int count = argc > 3 ? std::stoi(argv[3]) : 5000;
    const fs::path stick = work / "stick";
    const fs::path pioneer = stick / "PIONEER";

    // The stick, made once and kept for the next run.
    std::vector<domain::Track> tracks;
    const auto made = std::chrono::steady_clock::now();
    std::mt19937 random(149);
    std::uniform_real_distribution<float> level(0.0f, 1.0f);
    bool built = false;
    for (int i = 0; i < count; ++i) {
        char folder[64];
        std::snprintf(folder, sizeof folder, "/PIONEER/USBANLZ/P%03X/%08X/ANLZ0000.DAT", i % 0x80, 0x10000 + i);
        const std::string analyzePath = folder;
        const std::string trackPath = "/Contents/Bench/Track " + std::to_string(i) + ".mp3";
        const fs::path dat = stick / pathFromUtf8(analyzePath.substr(1));
        if (!fs::exists(dat)) {
            built = true;
            infrastructure::rekordbox::NewAnlzInput input;
            input.trackPath = trackPath;
            input.sampleRateHz = 44100;
            const double bpm = 120.0 + (i % 40);
            for (double t = 250.0; t < 360000.0; t += 60000.0 / bpm) {
                domain::Beat beat;
                beat.timeMs = t;
                beat.beatInBar = 0;
                input.beats.push_back(beat);
            }
            input.beats.front().beatInBar = 1;
            input.waveform.sampleRateHz = 44100;
            input.waveform.sampleCount = 44100ull * 360;
            input.waveform.entries.resize(150 * 360);
            for (auto &entry : input.waveform.entries) {
                entry.low = level(random);
                entry.mid = level(random);
                entry.high = level(random);
                entry.overall = std::max({entry.low, entry.mid, entry.high});
            }
            const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
            fs::create_directories(dat.parent_path());
            const std::string stem = pathToUtf8(dat).substr(0, pathToUtf8(dat).size() - 3);
            std::ofstream(pathFromUtf8(stem + "DAT"), std::ios::binary) << files.dat;
            std::ofstream(pathFromUtf8(stem + "EXT"), std::ios::binary) << files.ext;
            std::ofstream(pathFromUtf8(stem + "2EX"), std::ios::binary) << files.twoEx;
        }
        domain::Track track;
        track.format = "rekordbox";
        track.sourceId = std::to_string(i + 1);
        track.title = "Track " + std::to_string(i);
        track.artist = "Bench";
        track.filename = "Track " + std::to_string(i) + ".mp3";
        track.filePath = pathToUtf8(stick) + trackPath;
        track.durationSeconds = 360.0;
        track.bpm = 120.0 + (i % 40);
        track.analysisFile = analyzePath;
        track.catalogRows = {{"rekordbox", track.sourceId, {}, analyzePath, track.bpm},
                             {"onelibrary", track.sourceId, {}, analyzePath, track.bpm}};
        tracks.push_back(std::move(track));
    }
    if (!fs::exists(stick / "Engine Library")) {
        fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    }
    infrastructure::engine::LibdjinteropEngineReader engineReader(pathToUtf8(stick / "Engine Library"));
    int engineRows = 0;
    for (auto &row : application::ScanLibrary(engineReader).execute()) {
        if (row.title.empty() || !row.streamingSource.empty()) {
            continue;
        }
        row.catalogRows = {{"engine", row.sourceId, {}, {}, row.bpm}};
        tracks.push_back(std::move(row));
        ++engineRows;
    }
    int stickFiles = 0;
    const std::uint64_t stickBytes = bytesUnder(pioneer, &stickFiles);
    std::cout << "stick: " << count << " rekordbox tracks (" << stickFiles << " analysis files, "
              << stickBytes / 1024 / 1024 << " MB), " << engineRows << " Engine rows; "
              << (built ? "made in " + std::to_string(seconds(made)) + " s" : std::string("made before")) << std::endl;

    const fs::path storeDir = work / "store";
    fs::remove_all(storeDir);
    local::MetadataStore store(storeDir / "metadata.db");
    local::MetadataSource source;
    source.stickRoot = stick;
    source.libraryId = "bench";
    source.stickLabel = "BENCH";
    source.catalogModifiedAt = 1'750'000'000;
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    auto at = std::chrono::steady_clock::now();
    const auto stored = store.store(tracks, source, progress, cancel);
    std::cout << "rows stored: " << stored.tracksAdded << " in " << seconds(at) << " s, peak " << peakKb() / 1024
              << " MB" << std::endl;

    // As the GUI runs it (#149, second review): the scan counts what a
    // Save would keep (countOnly), the Save finds every stored track's row
    // (rowIdsFor()) and keeps the analyses of the whole stick, and the read
    // after it counts again.
    source.wholeStick = tracks;
    for (int run = 1; run <= 2; ++run) {
        local::AnalysisBackupOptions counting;
        counting.countOnly = true;
        at = std::chrono::steady_clock::now();
        const auto counted = local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), stick, counting,
                                                   progress, cancel);
        std::cout << "run " << run << ", the scan's count: " << seconds(at) << " s, " << counted.tracksToKeep
                  << " tracks to keep" << std::endl;
        at = std::chrono::steady_clock::now();
        const auto rowIds = store.rowIdsFor(tracks, source);
        const double rowsSeconds = seconds(at);
        at = std::chrono::steady_clock::now();
        const auto summary = local::backUpAnalyses(store, tracks, rowIds, stick, {}, progress, cancel);
        int files = 0;
        const std::uint64_t bytes = bytesUnder(store.analysisDir(), &files);
        std::cout << "run " << run << ", the Save: rows found in " << rowsSeconds << " s, analyses " << seconds(at)
                  << " s; read " << summary.analysesRead << ", unchanged " << summary.analysesUnchanged
                  << ", records added " << summary.analysesAdded << ", parts written " << summary.filesAdded
                  << ", unreadable " << summary.unreadable << "; store's analysis folder " << files << " files, "
                  << bytes / 1024 / 1024 << " MB; metadata.db " << fs::file_size(storeDir / "metadata.db") / 1024
                  << " kB; peak " << peakKb() / 1024 << " MB" << std::endl;
    }
    return 0;
}
