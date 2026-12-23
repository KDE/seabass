// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Matching's listen pass on what it really reads: the grids of a
// committed stick fixture (one_stick_two_catalogs, copied to scratch)
// through MixFitController::libraryGrids for rekordbox and OneLibrary,
// and of anonymized_library's Engine library (the other's Engine rows
// carry no beat data), and then the whole pass, the real decoder included, over
// a few of its tracks whose audio is made here from their own grids: a
// click on every beat and a low body 40 ms after it.
//
//   mix_fit_real_sources_test <one_stick_two_catalogs> <anonymized_library/engine>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/mix_fit_controller.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/mix_cache.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::MixFitController;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

bool waitFor(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > ms) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return true;
}

std::vector<MixFitController::Candidate> candidatesOf(const std::vector<seabass::domain::Track> &tracks)
{
    std::vector<MixFitController::Candidate> out;
    for (const auto &t : tracks) {
        if (t.streamingSource.empty() && !t.filePath.empty()) {
            out.push_back({t.filePath, t.sourceId, t.analysisFile, t.durationSeconds});
        }
    }
    return out;
}

void checkGrids(const std::string &format, const MixFitController::Grids &grids, std::size_t candidates,
                std::size_t atLeast)
{
    // A track there with no beats is one whose grid could not be read.
    std::size_t withBeats = 0;
    for (const auto &entry : grids) {
        withBeats += entry.second.empty() ? 0 : 1;
    }
    std::cout << format << ": " << withBeats << " grids of " << candidates << " tracks, "
              << grids.size() - withBeats << " that could not be read\n";
    check(candidates > 0, format + ": tracks read");
    check(withBeats >= atLeast, format + ": " + std::to_string(withBeats) + " grids, at least "
                                    + std::to_string(atLeast) + " expected");
    for (const auto &[file, beats] : grids) {
        if (beats.empty()) {
            continue;
        }
        bool ordered = true;
        for (std::size_t k = 1; k < beats.size(); ++k) {
            ordered = ordered && beats[k].timeMs >= beats[k - 1].timeMs;
        }
        check(ordered, format + ": a grid in order for " + file);
    }
}

// 60 s of 16-bit mono at 44.1 kHz: a click on every beat of `beats` and a
// 55 Hz body peaking 40 ms after it.
void writeTrack(const fs::path &file, const std::vector<seabass::domain::Beat> &beats)
{
    constexpr int Rate = 44100;
    constexpr int Seconds = 60;
    std::vector<double> mix(static_cast<std::size_t>(Rate * Seconds), 0.0);
    for (const auto &beat : beats) {
        const double at = beat.timeMs / 1000.0;
        if (at < 0.0 || at > Seconds - 1.0) {
            continue;
        }
        for (int i = 0; i < Rate / 5; ++i) {
            const double since = static_cast<double>(i) / Rate;
            const double fromPeak = (since - 0.040) / 0.012;
            const double click = 0.4 * std::exp(-since / 0.002) * std::sin(2.0 * std::numbers::pi * 5000.0 * since);
            const double body = 0.6 * std::exp(-0.5 * fromPeak * fromPeak) * std::sin(2.0 * std::numbers::pi * 55.0 * (at + since));
            mix[static_cast<std::size_t>(at * Rate) + static_cast<std::size_t>(i)] += click + body;
        }
    }
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    const auto u32 = [&out](std::uint32_t v) { out.write(reinterpret_cast<const char *>(&v), 4); };
    const auto u16 = [&out](std::uint16_t v) { out.write(reinterpret_cast<const char *>(&v), 2); };
    const auto frames = static_cast<std::uint32_t>(mix.size());
    out << "RIFF";
    u32(36 + frames * 2);
    out << "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(Rate);
    u32(Rate * 2);
    u16(2);
    u16(16);
    out << "data";
    u32(frames * 2);
    for (const double v : mix) {
        const auto sample = static_cast<std::int16_t>(std::lround(std::clamp(v, -1.0, 1.0) * 32000.0));
        out.write(reinterpret_cast<const char *>(&sample), 2);
    }
}

MixFitController::Library libraryOf(const std::string &format, const std::string &path, const std::string &root)
{
    MixFitController::Library library;
    library.format = format;
    library.libraryPath = path;
    library.stickRoot = root;
    library.libraryId = QStringLiteral("lib-real-sources");
    library.stickIdentity = QStringLiteral("id-real-sources");
    return library;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();
    seabass::tests::assumeNothingElseRunning();
    // Never the user's own lock directory, run outside ctest as well.
    if (qEnvironmentVariableIsEmpty("SEABASS_HOME")) {
        qputenv("SEABASS_HOME", seabass::pathToUtf8(seabass::testing::scratchRoot() / "seabass_mix_fit_home").c_str());
    }
    QCoreApplication app(argc, argv);
    if (argc != 3) {
        std::cerr << "usage: mix_fit_real_sources_test <one_stick_two_catalogs> <anonymized_library/engine>\n";
        return 2;
    }
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_mix_fit_real_sources";
    fs::remove_all(stick);
    fs::copy(seabass::pathFromUtf8(argv[1]), stick, fs::copy_options::recursive);
    const fs::path other = seabass::testing::scratchRoot() / "seabass_mix_fit_real_sources_engine";
    fs::remove_all(other);
    fs::create_directories(other);
    fs::copy(seabass::pathFromUtf8(argv[2]), other / "engine", fs::copy_options::recursive);
    const std::string root = seabass::pathToUtf8(stick);
    const std::string pioneer = seabass::pathToUtf8(stick / "rekordbox");
    const std::string engine = seabass::pathToUtf8(other / "engine");
    const seabass::application::CancellationToken cancel;

    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordboxReader(pioneer);
    const auto rekordbox = candidatesOf(rekordboxReader.readTracks());
    const MixFitController::Library rekordboxLibrary = libraryOf("rekordbox", pioneer, root);
    const auto rekordboxGrids = MixFitController::libraryGrids(rekordboxLibrary, rekordbox, cancel);
    checkGrids("rekordbox", rekordboxGrids, rekordbox.size(), 99);

    seabass::infrastructure::onelibrary::OneLibraryReader oneLibraryReader(pioneer);
    const auto oneLibrary = candidatesOf(oneLibraryReader.readTracks());
    checkGrids("onelibrary", MixFitController::libraryGrids(libraryOf("onelibrary", pioneer, root), oneLibrary, cancel),
               oneLibrary.size(), 99);

    seabass::infrastructure::engine::LibdjinteropEngineReader engineReader(engine);
    const auto engineTracks = candidatesOf(engineReader.readTracks());
    // 353 of its rows carry beat data, 257 a grid Seabass reads (as
    // readBeatGrids() gives it to every other caller).
    // The reader itself: a track whose grid cannot be read is named as
    // such, never also given a grid, and every one named is a track asked.
    {
        std::vector<std::string> ids;
        for (const auto &c : engineTracks) {
            ids.push_back(c.sourceId);
        }
        std::string error;
        std::vector<std::string> unreadable;
        const auto read = seabass::infrastructure::engine::readBeatGrids(engine, ids, {}, &error, &unreadable);
        std::cout << "engine reader: " << read.size() << " grids, " << unreadable.size() << " unreadable\n";
        check(error.empty(), "engine reader: the library read (" + error + ")");
        bool apart = true;
        for (const std::string &id : unreadable) {
            apart = apart && read.count(id) == 0 && std::find(ids.begin(), ids.end(), id) != ids.end();
        }
        check(apart, "engine reader: the unreadable are tracks asked, and have no grid");
        const auto viaPass = MixFitController::libraryGrids(libraryOf("engine", engine, seabass::pathToUtf8(other)),
                                                            engineTracks, cancel);
        std::size_t empty = 0;
        for (const auto &entry : viaPass) {
            empty += entry.second.empty() ? 1 : 0;
        }
        check(empty == unreadable.size(), "the pass counts each of them as could not be read");
    }
    checkGrids("engine",
               MixFitController::libraryGrids(libraryOf("engine", engine, seabass::pathToUtf8(other)), engineTracks, cancel),
               engineTracks.size(), 257);

    // The whole pass over three rekordbox tracks, their audio made from
    // their own grids.
    std::vector<MixFitController::Candidate> three;
    for (const auto &c : rekordbox) {
        const auto grid = rekordboxGrids.find(c.filePath);
        if (grid == rekordboxGrids.end() || grid->second.size() < 200 || !c.filePath.starts_with(root)) {
            continue;
        }
        writeTrack(seabass::pathFromUtf8(c.filePath), grid->second);
        three.push_back(c);
        if (three.size() == 3) {
            break;
        }
    }
    check(three.size() == 3, "three tracks with a long enough grid under the stick");
    MixFitController controller;
    controller.setLibrary(rekordboxLibrary, three);
    controller.activate();
    check(waitFor([&] { return controller.ready(); }), "the cache is read");
    controller.listen();
    check(controller.busy(), "the pass runs");
    check(waitFor([&] { return !controller.busy(); }), "and ends");
    check(controller.measuredCount() == 3,
          "all three listened to (" + std::to_string(controller.measuredCount()) + ", no grid "
              + std::to_string(controller.noGridCount()) + ", unreadable " + std::to_string(controller.unreadableCount())
              + ", " + controller.problem().toStdString() + ")");
    for (const auto &c : three) {
        const auto *m = controller.measuresFor(c.filePath);
        check(m && m->isValid(), "measured: " + (m ? std::string(musicanalyze::errorString(m->error)) : std::string("nothing")));
        check(m && m->kickLagMs && std::abs(*m->kickLagMs - 40.0) <= 3.0,
              "the body 40 ms after the click: " + (m && m->kickLagMs ? std::to_string(*m->kickLagMs) : std::string("none")));
    }
    check(seabass::infrastructure::local::MixCache(root).size() == 3, "kept on the stick");
    fs::remove_all(stick);
    fs::remove_all(other);
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "mix fit on real sources: all passed\n";
    return 0;
}
