// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A Database2/m.db that cannot be looked at is not a missing one (#415):
// every write that opens the library says so, and the 1.x database left
// beside it is not written in its place.

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>

#include <djinterop/djinterop.hpp>

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::engine;

namespace
{

const std::string guardSays = "Could not look at the Engine database";
int failures = 0;

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// What the call said when it refused; empty when it did not.
std::string refusal(const std::function<void()> &call)
{
    try {
        call();
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

void expectGuard(const std::string &said, const char *what)
{
    if (said.find(guardSays) == std::string::npos) {
        std::cout << "FAIL: " << what << " said: " << (said.empty() ? "nothing" : said) << std::endl;
        ++failures;
        return;
    }
    std::cout << what << " OK\n";
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_engine_unlookable_database_test";
    fs::remove_all(root);
    const fs::path library = root / "Engine Library";
    fs::create_directories(library);
    fs::create_directories(root / "Contents");
    for (const char *name : {"track.mp3", "moved.mp3", "new.mp3"}) {
        std::ofstream(root / "Contents" / name, std::ios::binary) << "AUDIO";
    }
    const std::string libraryPath = seabass::pathToUtf8(library);

    std::int64_t trackId = 0;
    // djinterop's handle gives no id; the first list of a new library is 1.
    const std::int64_t playlistId = 1;
    {
        auto db = djinterop::engine::create_database(libraryPath, djinterop::engine::engine_schema::schema_1_18_0_os);
        djinterop::track_snapshot snapshot;
        snapshot.relative_path = "../Contents/track.mp3";
        trackId = db.create_track(snapshot).id();
        db.create_root_playlist("Set");
    }
    const std::string before = bytesOf(library / "m.db");
    assert(!before.empty());

    fs::create_directories(library / "Database2");
    if (!seabass::testing::makeUnlookable(library / "Database2" / "m.db")) {
        return 0;
    }

    expectGuard(refusal([&] {
                    LibdjinteropEngineCueWriter writer(libraryPath);
                    writer.writeRating(std::to_string(trackId), 3);
                }),
                "the cue writer");

    {
        NewEngineTrack track;
        track.source.title = "New";
        track.source.filePath = seabass::pathToUtf8(root / "Contents" / "new.mp3");
        track.sampleRateHz = 44100.0;
        track.realEngineLibraryPath = libraryPath;
        EngineTrackCover cover;
        std::string error;
        const std::int64_t id = createEngineTrack(libraryPath, track, &cover, &error);
        assert(id == -1 && "no row is made");
        expectGuard(error, "creating a track");
    }

    expectGuard(refusal([&] {
                    setEngineTrackPath(libraryPath, libraryPath, seabass::pathToUtf8(root / "Contents" / "track.mp3"),
                                       seabass::pathToUtf8(root / "Contents" / "moved.mp3"));
                }),
                "setting a track's path");
    expectGuard(refusal([&] { (void)engineTracksInAnyPlaylist(libraryPath); }), "listing the tracks in playlists");
    expectGuard(refusal([&] { removeEngineTracks(libraryPath, {trackId}); }), "removing tracks");
    expectGuard(refusal([&] { deleteEnginePlaylistById(libraryPath, playlistId); }), "deleting a playlist");

    {
        SampleRateEntry entry;
        entry.trackId = trackId;
        entry.sampleRateFromFile = 48000.0;
        const SampleRateRepair repair = repairSampleRates(libraryPath, {entry});
        assert(repair.repaired == 0 && "no rate is written");
        expectGuard(repair.error, "writing sample rates");
    }

    assert(bytesOf(library / "m.db") == before && "the 1.x database beside it is as it was");

    fs::remove_all(root);
    if (failures != 0) {
        return 1;
    }
    std::cout << "engine_unlookable_database_test: all cases passed\n";
    return 0;
}
