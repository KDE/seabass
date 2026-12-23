// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The pairing of "<name> tracks" playlists on the Pioneer side with the
// Engine playlists whose own tracks they hold (#361), on the stick
// (<stick>/Seabass/playlist-tracks-children.tsv), over scratch
// directories standing in for sticks:
//
// - a round trip gives the pairings that were written, an Engine path
//   holding a tab, a newline and a backslash among them; the file is the
//   documented text with its version header;
// - a missing file is no pairings and no error, and reading creates
//   nothing;
// - every way the file can be wrong (another magic word or version, a
//   line with four fields, an unknown format, an id of 0 or with a
//   leading zero, a folder listed twice, a bad escape, no final newline,
//   an empty file) is nullopt with an error naming the file: never an
//   empty set, which would have Save make the child again;
// - the writer refuses a malformed pairing, leaving the old file as it
//   was, calls beforeWrite before the stick changes, and refuses a stick
//   root that is not a directory.

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "domain/playlist_tracks_child.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::local;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

fs::path freshStick(const std::string &name)
{
    const fs::path dir = testing::scratchRoot() / "playlist_tracks_children_file" / name;
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

std::string fileText(const fs::path &stick)
{
    std::ifstream in(infrastructure::paths::stickPlaylistTracksChildren(stick), std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

void putFile(const fs::path &stick, const std::string &text)
{
    const fs::path file = infrastructure::paths::stickPlaylistTracksChildren(stick);
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

const std::string Header = "seabass-playlist-tracks-children\t1\n";

}  // namespace

int main()
{
    const domain::PlaylistTracksChildren pairs{
        {"rekordbox", 12, 40, 7, "Warm Up"},
        {"onelibrary", 3, 9, 7, "Warm Up"},
        {"rekordbox", 13, 41, 8, "Odd\tname\nwith \\ in it"},
    };

    // 1. Round trip, and the file's text.
    {
        const fs::path stick = freshStick("round_trip");
        std::vector<std::string> before;
        std::string error;
        const bool wrote = writePlaylistTracksChildren(
            stick, pairs, [&](const std::string &path) { before.push_back(path); }, &error);
        check(wrote && error.empty(), "case 1: the write succeeds (" + error + ")");
        check(before.size() == 1
                  && before.front() == pathToUtf8(infrastructure::paths::stickPlaylistTracksChildren(stick)),
              "case 1: beforeWrite is called once with the file's path");
        const auto read = readPlaylistTracksChildren(stick, &error);
        check(read && error.empty() && *read == pairs, "case 1: the pairings come back as written");
        check(fileText(stick)
                  == Header + "rekordbox\t12\t40\t7\tWarm Up\nonelibrary\t3\t9\t7\tWarm Up\n"
                              "rekordbox\t13\t41\t8\tOdd\\tname\\nwith \\\\ in it\n",
              "case 1: the file is the documented text");
        check(domain::pairedChildOf(*read, "rekordbox", 12) && domain::pairedChildOf(*read, "rekordbox", 12)->childId == 40,
              "case 1: a pairing is found by format and folder");
        check(!domain::pairedChildOf(*read, "onelibrary", 12), "case 1: not by another format's folder id");
        check(domain::playlistTracksChildName("Warm Up") == "Warm Up tracks", "case 1: the child's name");
        std::cout << "case 1 (round trip, the documented text) " << (failures ? "FAILED" : "OK") << "\n";
    }

    // 2. A missing file: no pairings, no error, and nothing is created.
    {
        const fs::path stick = freshStick("missing");
        std::string error = "stale";
        const auto read = readPlaylistTracksChildren(stick, &error);
        check(read && read->empty() && error.empty(), "case 2: a missing file is no pairings, no error");
        check(!fs::exists(infrastructure::paths::stickPlaylistTracksChildren(stick))
                  && !fs::exists(stick / "Seabass"),
              "case 2: reading creates neither the file nor its directory");
        std::cout << "case 2 (a missing file is no pairings; reading writes nothing) OK\n";
    }

    // 3. Every malformed file is an error, never an empty set.
    {
        const std::vector<std::pair<std::string, std::string>> bad{
            {"empty file", ""},
            {"another magic word", "seabass-beat-grids\t1\n"},
            {"another version", "seabass-playlist-tracks-children\t2\n"},
            {"no version", "seabass-playlist-tracks-children\n"},
            {"four fields", Header + "rekordbox\t12\t40\t7\n"},
            {"six fields", Header + "rekordbox\t12\t40\t7\tA\tB\n"},
            {"unknown format", Header + "engine\t12\t40\t7\tA\n"},
            {"an id of 0", Header + "rekordbox\t0\t40\t7\tA\n"},
            {"a leading zero", Header + "rekordbox\t012\t40\t7\tA\n"},
            {"a negative id", Header + "rekordbox\t12\t-40\t7\tA\n"},
            {"not a number", Header + "rekordbox\t12\tx\t7\tA\n"},
            {"a folder twice", Header + "rekordbox\t12\t40\t7\tA\nrekordbox\t12\t41\t8\tB\n"},
            {"a bad escape", Header + "rekordbox\t12\t40\t7\tA\\x\n"},
            {"no final newline", Header + "rekordbox\t12\t40\t7\tA"},
        };
        for (const auto &[what, text] : bad) {
            const fs::path stick = freshStick("bad");
            putFile(stick, text);
            std::string error;
            const auto read = readPlaylistTracksChildren(stick, &error);
            check(!read, "case 3: " + what + " is refused");
            check(error.find("playlist-tracks-children.tsv") != std::string::npos,
                  "case 3: " + what + ": the error names the file (" + error + ")");
            check(fileText(stick) == text, "case 3: " + what + ": the file is left as it was");
        }
        // A file that cannot be opened at all: a directory where it goes.
        const fs::path stick = freshStick("directory");
        fs::create_directories(infrastructure::paths::stickPlaylistTracksChildren(stick));
        std::string error;
        check(!readPlaylistTracksChildren(stick, &error) && !error.empty(), "case 3: an unreadable file is an error");
        std::cout << "case 3 (every malformed or unreadable file is an error, never an empty set) "
                  << (failures ? "FAILED" : "OK") << "\n";
    }

    // 4. The writer refuses a malformed pairing and keeps the old file;
    //    it refuses a stick root that is not a directory.
    {
        const fs::path stick = freshStick("refusals");
        std::string error;
        check(writePlaylistTracksChildren(stick, {pairs.front()}, [](const std::string &) {}, &error),
              "case 4: a first file is written");
        const std::string kept = fileText(stick);
        const std::vector<std::pair<std::string, domain::PlaylistTracksChildren>> bad{
            {"unknown format", {{"engine", 1, 2, 3, "A"}}},
            {"an id of 0", {{"rekordbox", 1, 0, 3, "A"}}},
            {"a folder twice", {{"rekordbox", 1, 2, 3, "A"}, {"rekordbox", 1, 4, 5, "B"}}},
        };
        for (const auto &[what, refused] : bad) {
            bool called = false;
            error.clear();
            check(!writePlaylistTracksChildren(stick, refused, [&](const std::string &) { called = true; }, &error),
                  "case 4: " + what + " is refused");
            check(!error.empty() && !called, "case 4: " + what + ": said, and nothing backed up or written");
            check(fileText(stick) == kept, "case 4: " + what + ": the old file stays");
        }
        const fs::path notADirectory = stick / "a-file";
        std::ofstream(notADirectory) << "x";
        error.clear();
        check(!writePlaylistTracksChildren(notADirectory, pairs, [](const std::string &) {}, &error) && !error.empty(),
              "case 4: a stick root that is a file is refused");
        check(error.find("is not a folder") != std::string::npos
                  && error.find("plug the stick in again") != std::string::npos,
              "case 4: the refusal says what is wrong and what to do next (" + error + ")");
        // An empty list is written as the header alone: the file stays,
        // read back as no pairings.
        error.clear();
        check(writePlaylistTracksChildren(stick, {}, [](const std::string &) {}, &error) && fileText(stick) == Header,
              "case 4: no pairings is the header alone");
        std::cout << "case 4 (the writer refuses malformed pairings and keeps the old file) "
                  << (failures ? "FAILED" : "OK") << "\n";
    }

    // 5. Library Health compares playlists by path (#361): a membership of
    //    a paired child moves to its folder, so the child is compared as
    //    the Engine playlist it stands for, never as one Engine lacks.
    //    Ids are reused on the Pioneer side: a playlist with the child's
    //    id that is neither in a folder at the Engine playlist's path nor
    //    named "<folder> tracks" stays itself, and so do another format's
    //    rows and memberships without an id. Names come from the tree's
    //    titles, never cut from a path: a title may hold a "/".
    {
        const int before = failures;
        using seabass::domain::TracksChildNode;
        const seabass::domain::PlaylistTracksChildren pairs = {{"rekordbox", 10, 11, 7, "Holder"},
                                                               {"onelibrary", 20, 21, 7, "Holder"}};
        const auto row = [](const std::string &format, std::vector<seabass::domain::PlaylistMembership> in) {
            seabass::domain::Track t;
            t.format = format;
            t.playlists = std::move(in);
            return t;
        };
        const std::vector<TracksChildNode> holder = {{10, "Holder", {"Holder"}},
                                                     {11, "Holder/Holder tracks", {"Holder", "Holder tracks"}},
                                                     {12, "Holder/Inner", {"Holder", "Inner"}}};
        // Whether Engine's paired playlist holds a row's track: for a named
        // child it is never asked.
        const auto noEngine = [](const seabass::domain::PlaylistTracksChild &, const seabass::domain::Track &) {
            return false;
        };
        const auto allEngine = [](const seabass::domain::PlaylistTracksChild &, const seabass::domain::Track &) {
            return true;
        };
        std::vector<seabass::domain::Track> pdb = {
            row("rekordbox", {{"Holder/Holder tracks", 0, 11}, {"Holder/Inner", 0, 12}}),
            row("rekordbox", {{"Holder/Holder tracks", 1, 11}}),
            // No id known: the name alone proves nothing.
            row("rekordbox", {{"Holder/Holder tracks", 0, 0}}),
        };
        const int moved = seabass::domain::foldTracksChildMemberships(pdb, "rekordbox", pairs, holder, noEngine);
        check(moved == 2, "case 5: two memberships folded, got " + std::to_string(moved));
        check(pdb[0].playlists[0].name == "Holder" && pdb[0].playlists[0].playlistId == 10,
              "case 5: the child is read as its folder, by the folder's id");
        check(pdb[0].playlists[1].name == "Holder/Inner", "case 5: another playlist in the folder stays");
        check(pdb[1].playlists[0].name == "Holder" && pdb[1].playlists[0].position == 1,
              "case 5: the position is kept");
        check(pdb[2].playlists[0].name == "Holder/Holder tracks", "case 5: no id, no fold");
        // The titles move with the name (#324): still naming the child,
        // they would contradict it.
        std::vector<seabass::domain::Track> titled = {row("rekordbox", {{"Holder/Holder tracks", 0, 11, {"Holder", "Holder tracks"}}})};
        check(seabass::domain::foldTracksChildMemberships(titled, "rekordbox", pairs, holder, noEngine) == 1
                  && titled[0].playlists[0].titles == std::vector<std::string>{"Holder"},
              "case 5: a folded membership takes the folder's titles");

        // Renamed in rekordbox: the folder still spells Engine's path, and
        // the child holds only tracks of Engine's playlist.
        const std::vector<TracksChildNode> renamedTree = {{10, "Holder", {"Holder"}},
                                                          {11, "Holder/Renamed", {"Holder", "Renamed"}}};
        std::vector<seabass::domain::Track> renamed = {row("rekordbox", {{"Holder/Renamed", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(renamed, "rekordbox", pairs, renamedTree, allEngine) == 1
                  && renamed[0].playlists[0].name == "Holder",
              "case 5: a renamed child holding Engine's tracks alone folds too");

        // #392: renamed, and one of its tracks is not in Engine's playlist:
        // a re-export may have given the child's id to a playlist of the
        // user's in that folder. Not shown to be Seabass's, so none of it
        // folds.
        std::vector<seabass::domain::Track> foreign = {row("rekordbox", {{"Holder/Renamed", 0, 11}}),
                                                       row("rekordbox", {{"Holder/Renamed", 1, 11}})};
        foreign[0].filePath = "/stick/Contents/in-engine.mp3";
        foreign[1].filePath = "/stick/Contents/not-in-engine.mp3";
        const auto firstOnly = [](const seabass::domain::PlaylistTracksChild &pair, const seabass::domain::Track &t) {
            return pair.enginePath == "Holder" && t.filePath == "/stick/Contents/in-engine.mp3";
        };
        check(seabass::domain::foldTracksChildMemberships(foreign, "rekordbox", pairs, renamedTree, firstOnly) == 0
                  && foreign[0].playlists[0].name == "Holder/Renamed" && foreign[1].playlists[0].name == "Holder/Renamed",
              "case 5: a renamed child holding a track Engine's playlist lacks stays itself");
        // Renamed, and the folder no longer at Engine's path: nothing ties
        // it to Engine's playlist any more.
        std::vector<seabass::domain::Track> movedAway = {row("rekordbox", {{"Crates/Holder/Renamed", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(
                  movedAway, "rekordbox", pairs,
                  {{40, "Crates", {"Crates"}},
                   {10, "Crates/Holder", {"Crates", "Holder"}},
                   {11, "Crates/Holder/Renamed", {"Crates", "Holder", "Renamed"}}},
                  allEngine)
                      == 0,
              "case 5: a renamed child in a moved folder stays itself");
        // Renamed and empty: no track shows anything.
        std::vector<seabass::domain::Track> none = {row("rekordbox", {{"Holder/Other", 0, 12}})};
        check(seabass::domain::foldTracksChildMemberships(none, "rekordbox", pairs, renamedTree, allEngine) == 0,
              "case 5: an empty renamed child folds nothing");

        // The id taken by another playlist elsewhere, after a delete.
        std::vector<seabass::domain::Track> reused = {row("rekordbox", {{"Other/Something", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(
                  reused, "rekordbox", pairs,
                  {{10, "Holder", {"Holder"}}, {30, "Other", {"Other"}}, {11, "Other/Something", {"Other", "Something"}}},
                  allEngine)
                      == 0
                  && reused[0].playlists[0].name == "Other/Something",
              "case 5: a reused id elsewhere stays");

        // The folder moved on the Pioneer side, its title holding a "/":
        // the child still has the name Seabass gave it, read from the
        // titles. Cut at the last "/", the folder would be "B" and the
        // child seen as another playlist.
        std::vector<seabass::domain::Track> slashed = {row("rekordbox", {{"Crates/A/B/A/B tracks", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(
                  slashed, "rekordbox", pairs,
                  {{40, "Crates", {"Crates"}},
                   {10, "Crates/A/B", {"Crates", "A/B"}},
                   {11, "Crates/A/B/A/B tracks", {"Crates", "A/B", "A/B tracks"}}},
                  allEngine)
                      == 1
                  && slashed[0].playlists[0].name == "Crates/A/B",
              "case 5: a folder title holding a slash folds by its titles");

        // And the other way: a playlist of the user's named "B tracks" in
        // that folder took the child's id. Cut at the last "/", the folder
        // would be "B" and the playlist taken for Seabass's child.
        std::vector<seabass::domain::Track> lookalike = {row("rekordbox", {{"Crates/A/B/B tracks", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(
                  lookalike, "rekordbox", pairs,
                  {{40, "Crates", {"Crates"}},
                   {10, "Crates/A/B", {"Crates", "A/B"}},
                   {11, "Crates/A/B/B tracks", {"Crates", "A/B", "B tracks"}}},
                  allEngine)
                      == 0
                  && lookalike[0].playlists[0].name == "Crates/A/B/B tracks",
              "case 5: a playlist named after the last part of a slashed title stays");

        std::vector<seabass::domain::Track> one = {row("onelibrary", {{"Holder/Holder tracks", 0, 11}})};
        check(seabass::domain::foldTracksChildMemberships(one, "onelibrary", pairs, holder, allEngine) == 0
                  && one[0].playlists[0].name == "Holder/Holder tracks",
              "case 5: rekordbox's pair says nothing about OneLibrary's ids");
        std::cout << "case 5 (a paired child is compared as its Engine playlist) "
                  << (failures != before ? "FAILED" : "OK") << "\n";
    }

    // 6. #415: a read that stops at a line's end is a prefix, not the list.
    {
        const fs::path stick = freshStick("short_read");
        std::string error;
        check(writePlaylistTracksChildren(stick, pairs, [](const std::string &) {}, &error), "case 6: written");
        const std::string text = fileText(stick);
        const std::size_t stop = text.rfind('\n', text.size() - 2) + 1;
        infrastructure::readStopsAtForTesting() = [&](const std::string &) { return std::optional<std::size_t>(stop); };
        const auto read = readPlaylistTracksChildren(stick, &error);
        infrastructure::readStopsAtForTesting() = {};
        check(!read && !error.empty(), "case 6: a short read is refused");
        std::cout << "case 6 (a short read) done\n";
    }

    if (failures != 0) {
        std::cerr << failures << " checks failed\n";
        return 1;
    }
    return 0;
}
