// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The tracks deleted from the stick, as the record's companion keeps them
// (src/infrastructure/local/deleted_tracks_record.hpp).
//
// 1. A note lands on a stick without a companion and reads back whole.
// 2. A second note of the same file replaces the first, in other letters
//    too; its twin (the accent written otherwise) has a note of its own.
// 3. The genres and the lines of unknown kinds stay.
// 4. A track that is back loses its note, its twin and the others do not;
//    without a note of it nothing is written.
// 5. A d line that says too little is no deleted track, and is kept.
// 6. A companion of a newer Seabass is left as it is.

#include "infrastructure/local/deleted_tracks_record.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::local;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

bool holds(const std::vector<domain::DeletedTrack> &tracks, const std::string &path, const std::string &date)
{
    return std::any_of(tracks.begin(), tracks.end(),
                       [&](const auto &track) { return track.stickRelativePath == path && track.date == date; });
}

}  // namespace

int main()
{
    const fs::path root = testing::scratchRoot() / "deleted_tracks_record_test";
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path file = infrastructure::paths::stickRekordboxBaselineMore(root);
    std::string error;
    int writes = 0;
    const auto counted = [&](const std::string &) { ++writes; };
    const std::string composed = "Contents/Caf\xC3\xA9.mp3";
    const std::string decomposed = "Contents/Cafe\xCC\x81.mp3";

    require(noteTracksDeleted(root, {{"2026-12-25", "An\tArtist", "A Title", 200.6, "Contents/One.mp3"}}, counted, &error),
            "1: " + error);
    auto tracks = deletedTracks(root);
    require(tracks.size() == 1 && writes == 1, "1: one track, one write");
    require(tracks[0].date == "2026-12-25" && tracks[0].artist == "An\tArtist" && tracks[0].title == "A Title"
                && tracks[0].lengthSeconds == 201.0 && tracks[0].stickRelativePath == "Contents/One.mp3",
            "1: it reads back whole");

    require(noteTracksDeleted(root, {{"2026-12-26", "A", "B", 0.0, "contents/ONE.mp3"}, {"2026-12-26", "A", "C", 10, composed}},
                              counted, &error)
                && noteTracksDeleted(root, {{"2026-12-27", "A", "D", 10, decomposed}}, counted, &error),
            "2: " + error);
    tracks = deletedTracks(root);
    require(tracks.size() == 3 && holds(tracks, "contents/ONE.mp3", "2026-12-26") && holds(tracks, composed, "2026-12-26")
                && holds(tracks, decomposed, "2026-12-27"),
            "2: one note a file, the twins apart");
    require(std::any_of(tracks.begin(), tracks.end(), [](const auto &t) { return t.title == "B" && t.lengthSeconds == 0.0; }),
            "2: a length that is not known stays so");

    require(writeRekordboxBaselineMoreKind(root, "zz", {{"zz", false, "contents/x.mp3", {"later"}, {}}}, counted, &error), error);
    require(writeRekordboxBaselineMoreKind(root, "d",
                                           [&] {
                                               auto lines = readRekordboxBaselineMore(root).countedLines("d");
                                               lines.push_back({"d", false, "contents/short.mp3", {"2026-12-01", "A"}, {}});
                                               return lines;
                                           }(),
                                           counted, &error),
            error);
    writes = 0;
    require(forgetTrackDeleted(root, "Contents/Other.mp3", counted, &error) && writes == 0, "4: no note of it, no write");
    require(forgetTrackDeleted(root, composed, counted, &error) && writes == 1, "4: " + error);
    tracks = deletedTracks(root);
    require(tracks.size() == 2 && holds(tracks, decomposed, "2026-12-27") && holds(tracks, "contents/ONE.mp3", "2026-12-26"),
            "4: only its own note goes, and 5: the short line is no track");
    const auto reading = readRekordboxBaselineMore(root);
    require(reading.countedLines("zz").size() == 1, "3: a line of another kind stays");
    require(reading.countedLines("d").size() == 3, "5: the short line stays in the file");

    // 6.
    const std::string newer = [] {
        std::string problem;
        const std::string body = "seabass-rekordbox-baseline-more\t2\t\tSeabass 9\n";
        return gzipBytes(body + "#sha256\t" + infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(body)) + "\n", &problem)
            .value();
    }();
    std::ofstream(file, std::ios::binary) << newer;
    writes = 0;
    require(deletedTracks(root).empty(), "6: nothing read of it");
    require(!noteTracksDeleted(root, {{"2026-12-28", "A", "B", 1, "Contents/One.mp3"}}, counted, &error) && !error.empty(),
            "6: a note is refused, with why");
    require(forgetTrackDeleted(root, "Contents/One.mp3", counted, &error), "6: nothing to take away");
    require(writes == 0 && bytesOf(file) == newer, "6: the file is as it was");

    // 7. A damaged one: a note begins a new file, and that is told.
    std::ofstream(file, std::ios::binary) << "damaged";
    bool replaced = false;
    require(noteTracksDeleted(root, {{"2026-12-28", "A", "B", 1, "Contents/One.mp3"}}, counted, &error, &replaced) && replaced,
            "7: written over a damaged one, and told: " + error);
    require(noteTracksDeleted(root, {{"2026-12-28", "A", "C", 1, "Contents/Two.mp3"}}, counted, &error, &replaced) && !replaced,
            "7: not told of a sound one: " + error);
    require(deletedTracks(root).size() == 2, "7: both notes are there");

    // 8. Each path is made a key once, not once for every note.
    std::vector<domain::DeletedTrack> many;
    for (int i = 0; i < 1000; ++i) {
        many.push_back({"2026-12-28", "A", "B", 1, "Contents/Many/" + std::to_string(i) + ".mp3"});
    }
    require(noteTracksDeleted(root, many, counted, &error), "8: " + error);
    const std::uint64_t before = DeletedFiles::keysComputedForTesting();
    require(noteTracksDeleted(root, many, counted, &error), "8: " + error);
    const std::uint64_t keys = DeletedFiles::keysComputedForTesting() - before;
    std::cout << "1000 deleted again beside 1002: " << keys << " keys\n";
    require(deletedTracks(root).size() == 1002 && keys == 2002, "8: once each");

    fs::remove_all(root);
    std::cout << "deleted_tracks_record_test: all cases passed\n";
    return 0;
}
