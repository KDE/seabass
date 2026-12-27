// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Which files a delete of tracks is about (#473): two spellings of one path
// are one track, two files under one path key are two, and where the stick
// cannot say, the track is marked. The answer is the test's own, so that
// every disk runs all of it.

#include "application/use_cases/tracks_to_delete.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace seabass;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

domain::Track row(const std::string &format, const std::string &path, const std::string &title, const std::string &playlist = {})
{
    domain::Track track;
    track.format = format;
    track.filePath = path;
    track.title = title;
    if (!playlist.empty()) {
        track.playlists.push_back({playlist, 0});
    }
    return track;
}

}  // namespace

int main()
{
    namespace fs = std::filesystem;
    const fs::path folder = testing::scratchRoot() / "tracks_to_delete";
    fs::remove_all(folder);
    fs::create_directories(folder);
    const std::string composed = pathToUtf8(folder / pathFromUtf8("Caf\xC3\xA9.mp3"));
    const std::string decomposed = pathToUtf8(folder / pathFromUtf8("Cafe\xCC\x81.mp3"));
    const std::string alone = pathToUtf8(folder / "alone.mp3");
    for (const std::string &file : {composed, decomposed, alone}) {
        std::ofstream(pathFromUtf8(file)) << file;
    }
    int asked = 0;
    const auto saying = [&asked](std::optional<bool> answer) {
        asked = 0;
        return application::SameFile([&asked, answer](const std::string &, const std::string &) {
            ++asked;
            return answer;
        });
    };
    const std::vector<domain::PlaylistCatalog> catalogs = {
        {"rekordbox", {row("rekordbox", composed, "Composed"), row("rekordbox", alone, "Alone")}},
        {"engine", {row("engine", decomposed, "Decomposed"), row("engine", alone, "Alone"), row("engine", "", "Streamed", "Peak")}},
    };

    // Tracks in no playlist.
    {
        const auto one = application::tracksInNoPlaylist(catalogs, saying(true));
        require(one.tracks.size() == 2 && one.tracks[1].rows.size() == 2 && !one.tracks[1].fileUnsure,
                "two spellings of one file are one track");
        require(asked == 1, "the stick is asked about the one path spelled twice, not " + std::to_string(asked) + " times");
        const auto two = application::tracksInNoPlaylist(catalogs, saying(false));
        require(two.tracks.size() == 3 && two.tracks[1].filePath == composed && two.tracks[2].filePath == decomposed
                    && two.tracks[1].rows.size() == 1 && two.tracks[2].rows.size() == 1,
                "two files are two tracks");
        require(two.tracks[0].otherFiles.empty() && two.tracks[1].otherFiles == std::vector<std::string>{decomposed}
                    && two.tracks[2].otherFiles == std::vector<std::string>{composed},
                "each names the other, for the save to ask again");
        require(!two.tracks[1].fileUnsure && !two.tracks[2].fileUnsure, "neither of them in doubt");
        const auto unsure = application::tracksInNoPlaylist(catalogs, saying(std::nullopt));
        require(unsure.tracks.size() == 2 && unsure.tracks[1].fileUnsure && !unsure.tracks[0].fileUnsure,
                "no answer marks that track and no other");
        const std::vector<domain::PlaylistCatalog> plain = {catalogs[0]};
        application::tracksInNoPlaylist(plain, saying(true));
        require(asked == 0, "nothing is asked where every path has one spelling");
    }
    // A spelling that opens nothing is no second file: a stick may answer
    // "not there" for another spelling of a file it has.
    {
        const std::vector<domain::PlaylistCatalog> missing = {
            {"rekordbox", {row("rekordbox", alone, "Alone")}},
            {"engine", {row("engine", pathToUtf8(folder / "ALONE.mp3"), "Alone")}},
        };
        const auto scan = application::tracksInNoPlaylist(missing);
        require(scan.tracks.size() == 1 && scan.tracks[0].rows.size() == 2 && !scan.tracks[0].fileUnsure,
                "it goes with the one file that is there");
        const std::vector<domain::PlaylistCatalog> lost = {
            {"rekordbox", {row("rekordbox", pathToUtf8(folder / "lost.mp3"), "Lost")}},
            {"engine", {row("engine", pathToUtf8(folder / "LOST.mp3"), "Lost")}},
        };
        const auto none = application::tracksInNoPlaylist(lost);
        require(none.tracks.size() == 1 && none.tracks[0].rows.size() == 2 && !none.tracks[0].fileUnsure,
                "with no file there at all, the spellings are one track");
    }
    // Two tracks of ONE library whose names differ in how the accent is
    // written, and a file that is missing: neither goes with the other.
    // Spelled that way by two libraries it is one file, which does go.
    {
        const std::string there = pathToUtf8(folder / pathFromUtf8("Solo\xC3\xA9.mp3"));
        const std::string missing = pathToUtf8(folder / pathFromUtf8("Soloe\xCC\x81.mp3"));
        const application::SameFile bothOpen = [](const std::string &, const std::string &) { return std::optional<bool>(true); };
        for (const bool one : {true, false}) {
            if (one) {
                std::ofstream(pathFromUtf8(there)) << "the only one";
                if (fs::exists(pathFromUtf8(missing))) {
                    fs::remove(pathFromUtf8(there));
                    std::cout << "SKIPPED on a disk that takes both forms of an accent for one name\n";
                    continue;
                }
            }
            const std::string which = one ? "one there" : "both missing";
            const std::vector<domain::PlaylistCatalog> together = {
                {"rekordbox", {row("rekordbox", there, "There"), row("rekordbox", missing, "Missing", "Peak")}},
                {"engine", {row("engine", there, "There")}},
            };
            const auto listed = application::playlistTracksDeletion(together, "Peak");
            require(listed.going.empty() && listed.unsure.size() == 1 && !listed.unsure[0].twoFiles, which + ": the playlist's track stays");
            std::vector<domain::PlaylistCatalog> unlisted = together;
            unlisted[0].tracks[1].playlists.clear();
            const auto scan = application::tracksInNoPlaylist(unlisted);
            require(scan.tracks.size() == 1 && scan.tracks[0].fileUnsure && !scan.tracks[0].twoFiles, which + ": in no playlist, in doubt");
            for (const std::string &chosen : {there, missing}) {
                bool twoFiles = true;
                require(!application::spellingsOfOtherFiles(chosen, {{there, missing}, {there}}, {}, &twoFiles) && !twoFiles,
                        which + ": not known, whichever is chosen");
                require(application::spellingsOfOtherFiles(chosen, {{there}, {missing}}) == std::vector<std::string>{},
                        which + ": spelled so by two libraries, one file");
            }
            const std::vector<domain::PlaylistCatalog> apart = {{"rekordbox", {row("rekordbox", there, "One")}},
                                                                {"engine", {row("engine", missing, "One")}}};
            const auto single = application::tracksInNoPlaylist(apart);
            require(single.tracks.size() == 1 && single.tracks[0].rows.size() == 2 && !single.tracks[0].fileUnsure,
                    which + ": one file of two libraries goes");
            if (one) {
                fs::remove(pathFromUtf8(there));
            }
        }
        // Two rows of one library that both open the one file.
        require(application::spellingsOfOtherFiles(composed, {{composed, decomposed}}, bothOpen) == std::vector<std::string>{},
                "both open one file: the stick's answer holds");
        // Another letter case alone is one file, listed twice.
        infrastructure::paths::FolderNames folders;
        require(!application::mayBeTwoFiles({alone, pathToUtf8(folder / "ALONE.mp3")}, {}, folders), "capitals are no second track");
    }
    // Two files on the stick, of which the libraries name one or none, and
    // another spelling that names neither: it may mean either file. In
    // capitals, it opens nothing where the disk tells case apart, and one
    // of the two elsewhere.
    if (std::distance(fs::directory_iterator(folder), fs::directory_iterator()) == 3) {
        const std::string third = pathToUtf8(folder / pathFromUtf8("CAF\xC3\xA9.mp3"));
        const std::string fourth = pathToUtf8(folder / pathFromUtf8("CAFe\xCC\x81.mp3"));
        for (const std::string &named : {composed, decomposed, fourth}) {
            const std::vector<domain::PlaylistCatalog> unlisted = {
                {"rekordbox", {row("rekordbox", named, "Named", "Peak")}},
                {"engine", {row("engine", third, "Third")}},
            };
            const auto plan = application::playlistTracksDeletion(unlisted, "Peak");
            require(plan.going.empty() && plan.unsure.size() == 1, "beside a file no library names, the playlist's track stays: " + named);
            std::vector<domain::PlaylistCatalog> noPlaylist = unlisted;
            noPlaylist[0].tracks[0].playlists.clear();
            const auto scan = application::tracksInNoPlaylist(noPlaylist);
            require(scan.tracks.size() == 1 && scan.tracks[0].fileUnsure, "and so does one in no playlist: " + named);
            const bool allThere = fs::exists(pathFromUtf8(named)) && fs::exists(pathFromUtf8(third));
            require(scan.tracks[0].twoFiles == allThere && plan.unsure[0].twoFiles == allThere,
                    "a file that is missing is not two files that are there: " + named);
        }
        // As exFAT has it: the third spelling opens as one of the two, and
        // the folder lists only those. No library names a missing file.
        const bool made = !fs::exists(pathFromUtf8(third));
        if (made) {
            std::ofstream(pathFromUtf8(third)) << "one of the two";
        }
        infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &, std::set<std::string> &names) {
            names.erase(pathToUtf8(pathFromUtf8(third).filename()));
        });
        const auto scan = application::tracksInNoPlaylist({{"rekordbox", {row("rekordbox", composed, "Named")}},
                                                           {"engine", {row("engine", third, "Third")}}});
        require(scan.tracks.size() == 1 && scan.tracks[0].fileUnsure && scan.tracks[0].twoFiles,
                "two files that are there, and a spelling that may be either: the track says so");
        infrastructure::paths::setFolderListingRuleForTesting({});
        if (made) {
            fs::remove(pathFromUtf8(third));
        }
    } else {
        std::cout << "SKIPPED on a disk that takes both forms of an accent for one name\n";
    }
    // A playlist's tracks: the composed file in "Peak", the other in no
    // playlist.
    {
        std::vector<domain::PlaylistCatalog> peak = catalogs;
        peak[0].tracks[0].playlists.push_back({"Peak", 0});
        const auto one = application::playlistTracksDeletion(peak, "Peak", {}, saying(true));
        require(one.going.size() == 1 && one.going[0].rows.size() == 2 && one.unsure.empty(), "one file goes with both its rows");
        const auto two = application::playlistTracksDeletion(peak, "Peak", {}, saying(false));
        require(two.going.size() == 1 && two.going[0].rows.size() == 1 && two.going[0].filePath == composed && two.unsure.empty(),
                "of two files only the playlist's goes");
        const auto unsure = application::playlistTracksDeletion(peak, "Peak", {}, saying(std::nullopt));
        require(unsure.going.empty() && unsure.unsure.size() == 1 && unsure.staying.empty(), "one in doubt does not go, and is counted");
        // The other file in another playlist does not keep this one.
        peak[1].tracks[0].playlists.push_back({"Kept", 0});
        const auto apart = application::playlistTracksDeletion(peak, "Peak", {}, saying(false));
        require(apart.going.size() == 1 && apart.staying.empty(), "the other file's playlist is not this one's");
    }
    // One file: which spellings of its key are others.
    {
        using Others = std::vector<std::string>;
        require(application::spellingsOfOtherFiles(composed, {{composed, composed}}, saying(false)) == Others{} && asked == 0,
                "one spelling: none, and nothing is asked");
        require(application::spellingsOfOtherFiles(composed, {{composed}, {decomposed}}, saying(true)) == Others{}, "one file: none");
        require(application::spellingsOfOtherFiles(composed, {{decomposed, composed}, {decomposed}}, saying(false)) == Others{decomposed},
                "two files: the other, once");
        require(application::spellingsOfOtherFiles(decomposed, {{decomposed, composed}}, saying(false)) == Others{composed},
                "and the other way round");
        require(!application::spellingsOfOtherFiles(composed, {{decomposed}}, saying(std::nullopt)), "no answer: not known");
        const std::string gone = pathToUtf8(folder / "gone.mp3");
        require(application::spellingsOfOtherFiles(gone, {{gone}, {composed}}, saying(true)) == Others{}, "one that opens nothing goes with the only file");
        require(!application::spellingsOfOtherFiles(gone, {{composed, decomposed}}, saying(false)), "beside two files it is not known");
    }
    // A name a Mac cannot open or cannot tell from another is in doubt, all
    // libraries spelling it alike (#477).
    for (const auto trouble : {infrastructure::NameTrouble::Unopenable, infrastructure::NameTrouble::Twins}) {
        const bool closed = trouble == infrastructure::NameTrouble::Unopenable;
        const std::string what = closed ? "cannot be opened: " : "one of two: ";
        const std::string plain = pathToUtf8(folder / "plain.mp3");
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return pathToUtf8(path) == composed ? infrastructure::nameTroubleCode(trouble) : std::error_code();
        };
        const std::vector<domain::PlaylistCatalog> alike{
            {"rekordbox", {row("rekordbox", composed, "Accent"), row("rekordbox", plain, "Plain")}},
            {"engine", {row("engine", composed, "Accent")}}};
        const auto scan = application::tracksInNoPlaylist(alike, saying(true));
        require(scan.tracks.size() == 2, what + "both tracks are listed");
        for (const auto &track : scan.tracks) {
            const bool accent = track.filePath == composed;
            require(track.fileUnsure == accent && track.cannotOpen == (accent && closed) && track.twoFiles == (accent && !closed),
                    what + "only the one is in doubt, and how");
        }
        bool twoFiles = false;
        bool cannotOpen = false;
        require(!application::spellingsOfOtherFiles(composed, {{composed}, {composed}}, saying(true), &twoFiles, &cannotOpen)
                    && cannotOpen == closed && twoFiles == !closed,
                what + "and for one file");
        infrastructure::doubtAboutNameForTesting = nullptr;
    }
    // In a folder that could not be listed: in doubt, and neither of the two.
    {
        infrastructure::doubtAboutNameForTesting = [](const fs::path &) { return std::make_error_code(std::errc::io_error); };
        const std::string lost = pathToUtf8(folder / "lost.mp3");
        const auto scan = application::tracksInNoPlaylist({{"rekordbox", {row("rekordbox", lost, "Lost")}}}, saying(true));
        require(scan.tracks.size() == 1 && scan.tracks[0].fileUnsure && !scan.tracks[0].cannotOpen && !scan.tracks[0].twoFiles,
                "a file in an unread folder is in doubt");
        bool twoFiles = true;
        bool cannotOpen = true;
        require(!application::spellingsOfOtherFiles(lost, {{lost}}, saying(true), &twoFiles, &cannotOpen) && !cannotOpen && !twoFiles,
                "and for one file");
        infrastructure::doubtAboutNameForTesting = nullptr;
    }
    // A stop is heard while the paths are read.
    {
        bool stopped = false;
        try {
            application::tracksInNoPlaylist(catalogs, saying(true), [] { throw std::runtime_error("stop"); });
        } catch (const std::runtime_error &) {
            stopped = true;
        }
        require(stopped, "a stop ends it");
    }

    std::cout << "tracks_to_delete_test: all cases passed\n";
    return 0;
}
