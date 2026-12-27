// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rules Export Playlist to Another Stick (#347) decides by, without a
// stick: a file's place under a stick's root and back (a drive's root
// "E:/" too, its letter in either case), the warning when the source
// stick's libraries hold other tracks in the playlist, when a missing
// track is copied without asking again, and the question a song alike
// on the other stick turns a copy into, the playlist found by its whole
// name in each library (two of one name refused, a folder not one of
// them, a library whose playlist has other titles left aside), the
// titles it may take on the other stick, and the order of entries with
// one position.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "domain/matching_policy.hpp"
#include "gui/edit/playlist_export_prepare.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"

using namespace seabass::gui;
using namespace seabass::gui::playlist_export_rules;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

void places()
{
    require(placeUnder("/media/x/Contents/a.mp3", "/media/x") == "Contents/a.mp3", "a file under a root");
    require(placeUnder("/media/x/Contents/a.mp3", "/media/x/") == "Contents/a.mp3", "a root ending in a slash");
    require(placeUnder("/media/xy/Contents/a.mp3", "/media/x").empty(), "a root that is only the start of a name");
    require(placeUnder("/media/x", "/media/x").empty() && placeUnder("/media/x/", "/media/x").empty(),
            "the root itself is no place under it");
    require(placeUnder("/media/x/a.mp3", "").empty(), "no root, no place");
    // Anything but a drive letter compares as it is.
    require(placeUnder("/Media/x/a.mp3", "/media/x").empty(), "a path other than a drive's compares in its case");
    require(placeUnder("/media/x/a.mp3", "/media/X").empty(), "a last letter of a root compares in its case");

    // A drive's root, as Windows gives it.
    require(placeUnder("E:/Contents/a.mp3", "E:/") == "Contents/a.mp3", "a drive's root");
    require(placeUnder("E:/Contents/a.mp3", "E:") == "Contents/a.mp3", "a drive's root without its slash");
    require(placeUnder("e:/Contents/a.mp3", "E:/") == "Contents/a.mp3", "the drive letter in another case");
    require(placeUnder("E:/Contents/a.mp3", "e:/") == "Contents/a.mp3", "the root's letter in another case");
    require(placeUnder("F:/Contents/a.mp3", "E:/").empty(), "another drive");
    require(placeUnder("e:/Contents/a.mp3", "E:/contents").empty(), "past the drive letter, the case counts");
    require(placeUnder("e:/Stick/Contents/a.mp3", "E:/Stick") == "Contents/a.mp3", "a folder on a drive as root");
    require(placeUnder("/e/Contents/a.mp3", "E:/").empty(), "a path without a drive is not on one");

    // A catalog spells a track's file with the platform's own separators
    // (backslashes on Windows, trackFilePathOnStick's make_preferred), while
    // the export's roots are generic (pathToGenericUtf8). placeUnder folds
    // the file's spelling through std::filesystem the same way, so a
    // backslash-spelled path under a generic root keeps its place on
    // Windows. On POSIX a backslash is a file name character, nothing folds,
    // and the raw compare is the right one there.
    {
        const std::string root = "E:/Stick";
        const std::string catalogFile = "E:\\Stick\\Contents\\a b.mp3";
        const std::string genericFile = seabass::pathToGenericUtf8(seabass::pathFromUtf8(catalogFile));
        const std::string place = placeUnder(catalogFile, root);
        require(place == placeUnder(genericFile, root),
                "a catalog path in the platform's own spelling has the same place under a generic root as its generic spelling");
        if (genericFile != catalogFile) {
            require(place == "Contents/a b.mp3", "the backslash-spelled catalog path under the generic root has its place");
        } else {
            require(place.empty(), "where a backslash is a name character, that spelling is not under the root");
        }
    }

    require(underRoot("E:/", "Contents/a.mp3") == "E:/Contents/a.mp3", "under a drive's root, one slash");
    require(underRoot("/media/x", "Contents/a.mp3") == "/media/x/Contents/a.mp3", "under a root without a slash");
    require(underRoot("/media/x/", "Contents/a.mp3") == "/media/x/Contents/a.mp3", "under a root with a slash");
    for (const std::string root : {"E:/", "/media/x", "/media/x/"}) {
        require(placeUnder(underRoot(root, "Contents/a b.mp3"), root) == "Contents/a b.mp3",
                "a place goes under a root and comes back: " + root);
    }
    std::cout << "places under a root (a drive's in either case) OK\n";
}

void disagreement()
{
    const std::vector<std::string> four{"/s/Contents/1.mp3", "/s/Contents/2.mp3", "/s/Contents/3.mp3",
                                        "/s/Contents/4.mp3"};
    const std::vector<std::string> shuffled{four[2], four[0], four[3], four[1]};
    const std::string reordered = libraryDisagreement({{"rekordbox", four}, {"onelibrary", shuffled}}, "rekordbox");
    require(reordered == "This stick's libraries hold the playlist's tracks in another order (rekordbox 4, OneLibrary 4). "
                         "The export follows rekordbox.",
            "the same tracks in another order: warned as an order: " + reordered);
    require(libraryDisagreement({{"rekordbox", four}, {"onelibrary", four}}, "rekordbox").empty(),
            "the same tracks in the same order: no warning");
    std::vector<std::string> repeated = four;
    repeated.push_back(four[0]);
    const std::string twice = libraryDisagreement({{"rekordbox", four}, {"onelibrary", repeated}}, "rekordbox");
    require(twice.find("hold other tracks") != std::string::npos && twice.find("OneLibrary 5") != std::string::npos,
            "a track listed twice in one library is another entry, not the same tracks: " + twice);
    require(libraryDisagreement({{"rekordbox", four}}, "rekordbox").empty(), "one library: no warning");

    std::vector<std::string> five = four;
    five.push_back("/s/Contents/5.mp3");
    const std::string more = libraryDisagreement({{"rekordbox", four}, {"onelibrary", five}, {"engine", four}}, "rekordbox");
    require(more == "This stick's libraries hold other tracks in the playlist (rekordbox 4, OneLibrary 5, Engine DJ 4). "
                    "The export follows rekordbox.",
            "one more track in a library: each library's count and the one followed: " + more);

    const std::string empty = libraryDisagreement({{"rekordbox", four}, {"engine", {}}}, "rekordbox");
    require(empty.find("Engine DJ 0") != std::string::npos, "a library with the playlist empty holds other tracks too");

    std::vector<std::string> other = four;
    other.back() = "/s/Contents/6.mp3";
    const std::string swapped = libraryDisagreement({{"onelibrary", other}, {"rekordbox", four}}, "onelibrary");
    require(swapped.find("(OneLibrary 4, rekordbox 4)") != std::string::npos
                && swapped.find("follows OneLibrary") != std::string::npos,
            "as many tracks, one another: warned, and the library followed is named: " + swapped);
    std::cout << "the libraries holding other tracks: warned with the counts OK\n";
}

void copyWithoutAsking()
{
    const std::string copy = "copy";
    const std::string leave;
    const std::string onB = "/b/Contents/x.mp3";
    require(importAnyway(212.5, nullptr), "a length known from A's libraries: copied without asking again");
    require(!importAnyway(0.0, nullptr), "no length known: the import's look at B's songs still asks");
    require(importAnyway(0.0, &copy), "no length known, the copy asked for: copied");
    require(!importAnyway(0.0, &leave) && !importAnyway(0.0, &onB), "no length known, another answer: still asked");
    std::cout << "copied without asking only for a known length or a copy asked for OK\n";
}

void alikeBecomesAQuestion()
{
    const std::string alike = "/b/Contents/Other/same song.mp3";
    const auto copyRow = [] {
        PlaylistExportRow row;
        row.sourceFile = "/a/Contents/x.mp3";
        row.status = PlaylistExportRow::Status::Unsure;
        row.choice = "copy";
        row.answered = true;
        row.targetFile = "/b/Contents/x.mp3";
        return row;
    };

    // The copy was the answer to another question: B's song alike asks a
    // new one, the old answer not taken for it.
    PlaylistExportChoices choices;
    choices.unsure["/a/Contents/x.mp3"] = "copy";
    PlaylistExportRow row = copyRow();
    require(askAboutAlike(row, alike, choices), "a song alike on B: the question is open");
    require(row.status == PlaylistExportRow::Status::Unsure && !row.answered && row.choice.empty(),
            "the row is Unsure, unanswered, the copy no longer chosen");
    require(row.candidates.size() == 1 && row.candidates.front().first == alike, "B's song is its one candidate");
    require(row.reason.find("length alike") != std::string::npos, "the reason says why");

    choices.unsure["/a/Contents/x.mp3"] = alike;
    row = copyRow();
    require(!askAboutAlike(row, alike, choices) && row.answered && row.choice == alike && row.targetFile == alike,
            "B's song chosen: answered, B's file goes into the playlist");

    choices.unsure["/a/Contents/x.mp3"] = "";
    row = copyRow();
    require(!askAboutAlike(row, alike, choices) && row.answered && row.choice.empty(), "left out: answered");

    choices.unsure["/a/Contents/x.mp3"] = "/b/Contents/someone else.mp3";
    row = copyRow();
    require(askAboutAlike(row, alike, choices) && !row.answered, "a file that is not its candidate: still open");
    std::cout << "a song alike on B: the copy becomes a question OK\n";
}

void alikeWithoutAFile()
{
    // B lists a song alike whose file is gone: no candidate to choose, but
    // still a question (copy or leave out), never a row dropped silently.
    PlaylistExportChoices choices;
    PlaylistExportRow row;
    row.sourceFile = "/a/Contents/x.mp3";
    require(askAboutAlike(row, "", choices), "B's song alike without a file: the question is open");
    require(row.status == PlaylistExportRow::Status::Unsure && !row.answered && row.candidates.empty(),
            "the row is Unsure, unanswered, with no candidate");
    require(row.reason.find("its file is missing there or cannot be opened") != std::string::npos,
            "the reason says B's file is gone, or that a Mac cannot open it (#477)");

    choices.unsure["/a/Contents/x.mp3"] = "";
    row = PlaylistExportRow{};
    row.sourceFile = "/a/Contents/x.mp3";
    require(!askAboutAlike(row, "", choices) && row.answered && row.choice.empty(), "left out: answered");

    // "copy" never reaches this question: the copy asked for is imported
    // without the import's look at B's songs.
    const std::string copy = "copy";
    require(importAnyway(0.0, &copy), "copy asked for: copied without asking again");
    std::cout << "a song alike on B without its file: asked, not dropped OK\n";
}

using Nodes = std::vector<PlaylistPathsRead::Node>;

PlaylistPathsRead::Node node(const std::vector<std::string> &titles, bool folder = false, std::int64_t id = 0)
{
    std::string path;
    for (const std::string &title : titles) {
        path += (path.empty() ? "" : "/") + title;
    }
    return {path, titles, folder, id};
}

void twinsRefused()
{
    // Two playlists spelled "A/B" in one library: a folder A holding B,
    // and one at the top level whose title holds the "/".
    const FoundPlaylist twins = findPlaylist({{"rekordbox", {node({"A"}, true), node({"A", "B"}), node({"A/B"})}}}, "A/B");
    require(twins.refusal.find("two playlists listed as \"A/B\" in rekordbox") != std::string::npos,
            "two playlists of one name in a library: refused: " + twins.refusal);
    const FoundPlaylist engine = findPlaylist({{"engine", {node({"A"}, true), node({"A", "B"}), node({"A/B"})}}}, "A/B");
    require(!engine.refusal.empty(), "two in Engine: refused too");

    const FoundPlaylist one = findPlaylist({{"rekordbox", {node({"A"}, true), node({"A", "B"})}}}, "A/B");
    require(one.refusal.empty() && one.titles == std::vector<std::string>{"A", "B"} && one.holding.count("rekordbox"),
            "one playlist of the name: found by its titles");
    // Named as Browse lists two of one path, it says which one (#324).
    const FoundPlaylist top = findPlaylist({{"engine", {node({"A"}, true), node({"A", "B"}, false, 1), node({"A/B"}, false, 2)}}},
                                           "A/B (top level)");
    require(top.refusal.empty() && top.titles == std::vector<std::string>{"A/B"} && top.ids.count("engine") == 1
                && top.ids.at("engine") == 2,
            "listed with its place: that one is found");
    // Picked in rekordbox, where it is the only one: Engine's two refuse
    // nothing. The one of the same titles is it; two that cannot be told
    // apart are left out, and named.
    const Nodes unique{node({"A"}, true), node({"A", "B"}, false, 7)};
    const Nodes twinsThere{node({"A"}, true), node({"A/B"}, false, 8), node({"A", "B"}, false, 9)};
    const FoundPlaylist told = findPlaylist({{"engine", twinsThere}, {"rekordbox", unique}}, "A/B", "rekordbox");
    require(told.refusal.empty() && told.titles == std::vector<std::string>{"A", "B"},
            "picked where it is unique: not refused: " + told.refusal);
    require(told.ids == std::map<std::string, std::int64_t>{{"rekordbox", 7}, {"engine", 9}} && told.unclear.empty(),
            "Engine's is the one of those titles");
    const FoundPlaylist untold = findPlaylist(
        {{"engine", {node({"A", "B"}, false, 8), node({"A", "B"}, false, 9)}}, {"rekordbox", unique}}, "A/B", "rekordbox");
    require(untold.refusal.empty() && untold.holding == std::set<std::string>{"rekordbox"}
                && untold.unclear == std::vector<std::string>{"engine"},
            "two of the same titles in Engine: left out, rekordbox's is exported: " + untold.refusal);
    const FoundPlaylist pickedTwins = findPlaylist({{"rekordbox", unique}, {"engine", twinsThere}}, "A/B", "engine");
    require(pickedTwins.refusal.find("in Engine DJ") != std::string::npos, "picked where there are two: refused");
    std::cout << "two playlists of one name: refused OK\n";
}

void aFolderIsNoTwin()
{
    // export.pdb and OneLibrary: a folder holds no tracks, so a folder and
    // a playlist of one name leave no doubt which is meant.
    for (const char *format : {"rekordbox", "onelibrary"}) {
        const FoundPlaylist found = findPlaylist(
            {{format, {node({"A/B"}, true, 5), node({"A", "B"}, false, 7), node({"A"}, true, 6)}}}, "A/B");
        require(found.refusal.empty(), std::string("a folder of the name is no twin in ") + format + ": " + found.refusal);
        require(found.titles == std::vector<std::string>{"A", "B"}, "the playlist's titles, not the folder's");
        require(found.ids == std::map<std::string, std::int64_t>{{format, 7}},
                std::string("the playlist's own id, not the folder's, in ") + format);
    }
    const FoundPlaylist only = findPlaylist({{"rekordbox", {node({"Crates"}, true)}}}, "Crates");
    require(only.refusal.empty() && only.titles.empty(), "a folder alone is no playlist to export");

    // Engine: a playlist with children is a folder there and may hold
    // tracks, so it still counts.
    const FoundPlaylist engine = findPlaylist({{"engine", {node({"A/B"}, true), node({"A", "B"})}}}, "A/B");
    require(!engine.refusal.empty(), "an Engine folder of the name may hold tracks: still two");
    std::cout << "a folder of the name is no twin where it holds no tracks OK\n";
}

void otherTitlesLeftAside()
{
    // Engine's "A/B" is one title at the top level; rekordbox's is a
    // folder A holding B: another playlist, so Engine holds none of it.
    const FoundPlaylist found = findPlaylist(
        {{"rekordbox", {node({"A"}, true), node({"A", "B"})}}, {"engine", {node({"A/B"})}}}, "A/B");
    require(found.refusal.empty() && found.titles == std::vector<std::string>{"A", "B"},
            "the titles of the first library listing it");
    require(found.holding == std::set<std::string>{"rekordbox"}, "only rekordbox holds the playlist");
    require(found.otherTitles == std::vector<std::string>{"engine"}, "Engine's other playlist is named, not held");
    require(found.ids.size() == 1 && found.ids.count("rekordbox"), "no id is taken from Engine's other playlist");

    const FoundPlaylist same = findPlaylist(
        {{"rekordbox", {node({"A"}, true), node({"A", "B"})}}, {"onelibrary", {node({"A"}, true), node({"A", "B"})}}},
        "A/B");
    require(same.holding.size() == 2 && same.otherTitles.empty(), "the same titles: both hold it");
    std::cout << "a library whose playlist of the name has other titles: left aside OK\n";
}

void entriesOfOnePosition()
{
    std::vector<std::pair<int, std::string>> one{{2, "/s/Contents/c.mp3"}, {1, "/s/Contents/b.mp3"}, {1, "/s/Contents/a.mp3"}};
    std::vector<std::pair<int, std::string>> other{{1, "/s/Contents/a.mp3"}, {2, "/s/Contents/c.mp3"}, {1, "/s/Contents/b.mp3"}};
    sortEntries(one);
    sortEntries(other);
    require(one == other, "the same entries listed in another catalog order: the same order");
    require(one.front().second == "/s/Contents/a.mp3" && one.back().first == 2, "by position, then by file");
    std::cout << "entries of one position: in the order of their files OK\n";
}

void newNameUnreadableSaysWhy()
{
    require(newNameUnreadable({"engine"})
                == "The other stick's playlists could not be read in Engine DJ, so whether that name is free cannot be "
                   "told. Check the stick and try again.",
            "one library, named as the page names it");
    const std::string two = newNameUnreadable({"rekordbox", "onelibrary"});
    require(two.find("could not be read in rekordbox, OneLibrary, ") != std::string::npos, "two libraries: " + two);
    require(two.find("--") == std::string::npos && two.find("\xe2\x80\x94") == std::string::npos, "no dash stand-in");
    std::cout << "a new name with B's playlists unreadable: says which library and what to do OK\n";
}

void librariesAsThePageNamesThem()
{
    require(librariesNamed({"engine"}) == "Engine DJ", "Engine DJ, not its id");
    require(librariesNamed({"rekordbox", "onelibrary", "engine"}) == "rekordbox, OneLibrary, Engine DJ",
            "three libraries: " + librariesNamed({"rekordbox", "onelibrary", "engine"}));
    std::cout << "libraries named as the page names them OK\n";
}

void semicolonsOffered()
{
    require(nameWithoutSemicolon("Semi;colon") == "Semi, colon", "a ';' inside becomes \", \"");
    require(nameWithoutSemicolon(";colon") == "colon", "a leading ';' leaves no comma: " + nameWithoutSemicolon(";colon"));
    require(nameWithoutSemicolon("Peak; ") == "Peak", "a trailing ';' leaves no comma: " + nameWithoutSemicolon("Peak; "));
    require(nameWithoutSemicolon(" ;;Lid ;") == "Lid", "';' and spaces at both ends go");
    require(nameWithoutSemicolon("Peak,") == "Peak,", "a ',' of the title's own stays: " + nameWithoutSemicolon("Peak,"));
    require(nameWithoutSemicolon("A ; B") == "A, B", "' ; ' becomes one \", \": " + nameWithoutSemicolon("A ; B"));
    require(nameWithoutSemicolon("A;; B") == "A, B", "a run of ';' becomes one \", \": " + nameWithoutSemicolon("A;; B"));
    require(nameWithoutSemicolon("A  B") == "A  B", "spaces without a ';' stay as they are");
    require(nameWithoutSemicolon(";").empty(), "a ';' alone offers no name: " + nameWithoutSemicolon(";"));
    require(nameWithoutSemicolon(" ; ").empty(), "';' and spaces alone offer no name");
    require(nameWithoutSemicolon("Peak") == "Peak", "no ';': the title");
    std::cout << "the name offered for a ';' title: no ';', none at either end OK\n";
}

// Each library's row of the track, with that library's tempo.
seabass::domain::Track withTempos(const std::vector<std::pair<std::string, double>> &tempos)
{
    seabass::domain::Track track;
    track.bpm = tempos.front().second;
    for (const auto &[format, bpm] : tempos) {
        seabass::domain::CatalogRowRef row;
        row.format = format;
        row.bpm = bpm;
        track.catalogRows.push_back(row);
    }
    return track;
}

// The tempo differs in Engine alone, and the track's own (rekordbox's) is
// the same on both sticks: the page is given Engine's two, not "126.50
// BPM" twice under "the tempo differs".
void theTemposThatDiffer()
{
    const auto a = withTempos({{"rekordbox", 126.5}, {"engine", 126.5}});
    const auto b = withTempos({{"rekordbox", 126.5}, {"engine", 126.0}});
    PlaylistExportRow row;
    row.sourceBpm = a.bpm;
    row.targetBpm = b.bpm;
    askAboutDifference(row, differenceOf(a, b));
    require(row.status == PlaylistExportRow::Status::Differs && row.reason == "the tempo differs in Engine DJ",
            "asked about Engine's tempo: " + row.reason);
    require(row.sourceBpm == 126.5 && row.targetBpm == 126.0, "with Engine's tempos: " + std::to_string(row.targetBpm));

    // The cues the same way: one more in Engine than the other stick has,
    // where rekordbox has the most on both.
    auto cuesA = a;
    auto cuesB = a;
    const auto cueAt = [](double ms) {
        seabass::domain::CuePoint cue;
        cue.positionMs = ms;
        return cue;
    };
    for (auto *track : {&cuesA, &cuesB}) {
        track->catalogRows[0].cues = {cueAt(1000), cueAt(20000), cueAt(40000)};
        track->catalogRows[1].cues = {cueAt(1000)};
    }
    // Only the tempo differs: the cue counts beside it are Engine's too.
    auto tempoB = cuesB;
    tempoB.catalogRows[1].bpm = 126.0;
    PlaylistExportRow tempoRow;
    tempoRow.sourceCueCount = tempoRow.targetCueCount = 3;
    askAboutDifference(tempoRow, differenceOf(cuesA, tempoB));
    require(tempoRow.reason == "the tempo differs in Engine DJ" && tempoRow.sourceCueCount == 1 && tempoRow.targetCueCount == 1
                && tempoRow.sourceBpm == 126.5 && tempoRow.targetBpm == 126.0,
            "one library's cues and tempo on a line: " + std::to_string(tempoRow.sourceCueCount));
    for (auto *track : {&cuesA, &cuesB}) {
        track->catalogRows[1].bpm = 127.0;
    }
    cuesB.catalogRows[1].cues.push_back(cueAt(20000));
    PlaylistExportRow cueRow;
    cueRow.sourceCueCount = cueRow.targetCueCount = 3;
    askAboutDifference(cueRow, differenceOf(cuesA, cuesB));
    require(cueRow.reason == "the cues differ in Engine DJ" && cueRow.sourceCueCount == 1 && cueRow.targetCueCount == 2
                && cueRow.sourceBpm == 127.0 && cueRow.targetBpm == 127.0,
            "Engine's cue counts: " + cueRow.reason + ", " + std::to_string(cueRow.sourceCueCount) + " and "
                + std::to_string(cueRow.targetCueCount));
    cuesB.catalogRows[1].cues = {cueAt(5000)};
    require(differenceOf(cuesA, cuesB).text == "the cues differ in Engine DJ (as many, but not the same ones)",
            "the same count says so: " + differenceOf(cuesA, cuesB).text);

    require(differenceOf(a, a).text.empty(), "the same tempos everywhere are no question");
    require(differenceOf(a, withTempos({{"rekordbox", 126.5}})).text.empty(), "a library only one stick has is not compared");
    std::cout << "a question about a tempo shows the two that differ OK\n";
}

void cuesOfTheLibraryThatPlacesThem()
{
    const auto cue = [](double ms, bool guessed = false) {
        seabass::domain::CuePoint at;
        at.kind = seabass::domain::CuePoint::Kind::Hot;
        at.hotCueNumber = 1;
        at.positionMs = ms;
        if (guessed) {
            at.guessedRateOf = "file";
        }
        return at;
    };
    const auto takes = [](const std::vector<seabass::domain::CatalogRowRef> &rows) {
        seabass::domain::Track track;
        track.catalogRows = rows;
        const auto cues = cuesToTake(track);
        return cues.empty() ? 0.0 : cues.front().positionMs;
    };
    const auto row = [](const char *format, const std::vector<seabass::domain::CuePoint> &cues) {
        return seabass::domain::CatalogRowRef{format, "1", cues};
    };
    require(takes({row("rekordbox", {cue(2)}), row("engine", {cue(1)})}) == 1.0, "Engine's cues come first");
    require(takes({row("rekordbox", {cue(2)}), row("engine", {})}) == 2.0, "rekordbox's where Engine has none");
    require(takes({row("onelibrary", {cue(3)}), row("rekordbox", {})}) == 3.0, "OneLibrary's where rekordbox has none");
    require(takes({row("rekordbox", {cue(2)}), row("engine", {cue(0), cue(1, true)})}) == 2.0,
            "rekordbox's where one of Engine's is placed at a guess");
    require(takes({row("onelibrary", {cue(3)}), row("engine", {cue(1, true)})}) == 3.0, "or OneLibrary's");
    require(takes({row("rekordbox", {}), row("engine", {cue(1, true)})}) == 1.0,
            "Engine's all the same where no library has another: the track is then left out");
    std::cout << "the cues taken are of a library that knows where they are OK\n";

    const auto behind = [](const std::vector<seabass::domain::CatalogRowRef> &rows) {
        seabass::domain::Track track;
        track.catalogRows = rows;
        return seabass::gui::playlist_export_rules::engineCuesStayBehind(track);
    };
    require(behind({row("rekordbox", {cue(2000)}), row("engine", {cue(3000, true)})}), "Engine's are passed over");
    require(!behind({row("rekordbox", {cue(2000)}), row("engine", {cue(3000)})}), "Engine's go along");
    require(!behind({row("rekordbox", {}), row("engine", {cue(3000, true)})}), "nothing goes along: the track is left out");
    require(!behind({row("rekordbox", {cue(2000)}), row("engine", {cue(500, true)})}), "a stray cue is none to miss");
    using seabass::gui::playlist_export_rules::engineCuesStayBehindWarning;
    require(engineCuesStayBehindWarning({"One"}).find("for \"One\" stay behind") != std::string::npos, "one track by its title");
    const std::string many = engineCuesStayBehindWarning(std::vector<std::string>(12, "T"));
    require(many.find("for 12 tracks stay behind") != std::string::npos && many.find("\"T\" and 2 more.") != std::string::npos,
            "many tracks in one warning");
    std::cout << "Engine cues that stay behind are said OK\n";
}

// #506: tracks to copy whose artist, album or key export.pdb could not
// read are named, with what to do.
void namesUnreadSaid()
{
    using seabass::gui::playlist_export_rules::namesUnreadWarning;
    require(namesUnreadWarning({"One"})
                == "The title, artist, album or key of \"One\" could not be read from export.pdb, so it may go to the other "
                   "stick without them. Export your library from rekordbox again first.",
            "one track by its title: " + namesUnreadWarning({"One"}));
    const std::string many = namesUnreadWarning(std::vector<std::string>(12, "T"));
    require(many.find("The title, artist, album or key of 12 tracks could not be read from export.pdb (\"T\"") == 0
                && many.find("\"T\" and 2 more), so they may go") != std::string::npos
                && many.find("Export your library from rekordbox again first.") != std::string::npos,
            "many tracks in one warning: " + many);
    std::cout << "tracks with unread names are said OK\n";
}

// #508, the review's S2 and S3: tracks to copy whose cue points, cover or
// comment export.pdb could not read are named the same way.
void unreadFieldsSaid()
{
    namespace rules = seabass::gui::playlist_export_rules;
    const std::string remedy = " Export your library from rekordbox again first.";
    const auto one = [&](const std::string &said, const std::string &expected, const char *what) {
        require(said == expected + remedy, std::string(what) + ", one track: " + said);
    };
    one(rules::cuesUnreadWarning({"One"}),
        "The cue points of \"One\" could not be read from export.pdb, so it may go to the other stick without them.",
        "cues");
    one(rules::artworkUnreadWarning({"One"}),
        "The cover of \"One\" could not be read from export.pdb, so it may go to the other stick without one.",
        "cover");
    one(rules::commentUnreadWarning({"One"}),
        "The comment of \"One\" could not be read from export.pdb, so it may go to the other stick without one.",
        "comment");
    const std::vector<std::string> twelve(12, "T");
    const auto many = [&](const std::string &said, const std::string &head, const char *what) {
        require(said.find(head + " of 12 tracks could not be read from export.pdb (\"T\"") == 0
                    && said.find("\"T\" and 2 more), so they may go to the other stick without them.") != std::string::npos
                    && said.find(remedy) != std::string::npos,
                std::string(what) + ", many tracks in one warning: " + said);
    };
    many(rules::cuesUnreadWarning(twelve), "The cue points", "cues");
    many(rules::artworkUnreadWarning(twelve), "The covers", "covers");
    many(rules::commentUnreadWarning(twelve), "The comments", "comments");
    std::cout << "tracks with unread cues, cover or comment are said OK\n";
}

// A track whose Engine row holds nothing a DJ placed: only the main cue
// Engine's analysis set on the first beat, a few hundred ms in, as every
// track Engine DJ or a player analysed and nobody cued has (junk_cue.hpp:
// 286, 339, 539, 750 ms seen on real sticks), or a stray cue in the first
// second. rekordbox has the DJ's hot cues for it. Those are what the DJ
// expects on the other stick; Engine's lone main cue is not cues to
// prefer over them.
void rekordboxHotCuesOverEnginesUntouchedMainCue()
{
    using seabass::domain::CuePoint;
    const auto hot = [](int pad, double ms) {
        CuePoint at;
        at.kind = CuePoint::Kind::Hot;
        at.hotCueNumber = pad;
        at.positionMs = ms;
        return at;
    };
    // As the Engine reader gives a main cue: one memory cue, no number.
    const auto mainCue = [](double ms) {
        CuePoint at;
        at.kind = CuePoint::Kind::Memory;
        at.positionMs = ms;
        return at;
    };
    const auto takes = [](const std::vector<seabass::domain::CatalogRowRef> &rows) {
        seabass::domain::Track track;
        track.catalogRows = rows;
        return cuesToTake(track);
    };
    const auto row = [](const char *format, const std::vector<CuePoint> &cues) {
        return seabass::domain::CatalogRowRef{format, "1", cues};
    };
    const auto hasHotCues = [](const std::vector<CuePoint> &cues, const std::vector<CuePoint> &wanted) {
        for (const CuePoint &want : wanted) {
            bool found = false;
            for (const CuePoint &cue : cues) {
                found = found
                        || (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == want.hotCueNumber
                            && std::abs(cue.positionMs - want.positionMs) < 1.0);
            }
            if (!found) {
                return false;
            }
        }
        return true;
    };
    // Each its own check, all run before the case ends.
    int failed = 0;
    const auto check = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAILED: " << what << "\n";
            ++failed;
        }
    };
    const auto behind = [](const std::vector<seabass::domain::CatalogRowRef> &rows) {
        seabass::domain::Track track;
        track.catalogRows = rows;
        return engineCuesStayBehind(track);
    };
    const auto from = [](const std::vector<seabass::domain::CatalogRowRef> &rows) {
        seabass::domain::Track track;
        track.catalogRows = rows;
        return cuesTakenFrom(track);
    };
    const std::vector<CuePoint> djs = {hot(1, 32000.0), hot(2, 64000.0), hot(3, 96000.0)};
    for (const double at : {286.0, 539.0, 750.0}) {
        const std::vector<seabass::domain::CatalogRowRef> rows = {row("rekordbox", djs), row("engine", {mainCue(at)})};
        const auto cues = takes(rows);
        std::cout << "  Engine's main cue at " << at << " ms alone: " << cues.size() << " cue(s) taken, the first at "
                  << (cues.empty() ? -1.0 : cues.front().positionMs) << " ms\n";
        const std::string ms = std::to_string(static_cast<int>(at)) + " ms";
        check(hasHotCues(cues, djs) && cues.size() == djs.size(),
              "rekordbox's hot cues go along, and no main cue with them, where Engine has only its main cue at " + ms);
        check(from(rows) == "rekordbox", "they come from rekordbox where Engine has only its main cue at " + ms);
        check(!behind(rows), "nothing stays behind where Engine has only its main cue at " + ms);
    }
    const std::vector<seabass::domain::CatalogRowRef> strayRows = {row("rekordbox", djs), row("engine", {hot(1, 7.0)})};
    check(hasHotCues(takes(strayRows), djs), "rekordbox's hot cues go along where Engine has only a stray cue at 7 ms");
    // OneLibrary's where rekordbox has none, past Engine's main cue too.
    const std::vector<seabass::domain::CatalogRowRef> oneRows = {row("onelibrary", djs), row("rekordbox", {}),
                                                                 row("engine", {mainCue(286.0)})};
    check(hasHotCues(takes(oneRows), djs) && from(oneRows) == "onelibrary",
          "OneLibrary's hot cues go along where Engine has only its main cue and rekordbox none");
    // A memory cue the DJ set further in is a cue: Engine's go along.
    const std::vector<seabass::domain::CatalogRowRef> setRows = {row("rekordbox", djs),
                                                                 row("engine", {mainCue(40000.0)})};
    const auto set = takes(setRows);
    check(set.size() == 1 && set.front().positionMs == 40000.0 && from(setRows) == "engine",
          "Engine's cues go along where it has a memory cue the DJ set at 40 s");
    // No library with a cue a DJ set: as before, Engine's main cue and all.
    const std::vector<seabass::domain::CatalogRowRef> noneRows = {row("rekordbox", {hot(1, 7.0)}),
                                                                  row("engine", {mainCue(286.0)})};
    const auto none = takes(noneRows);
    check(none.size() == 1 && none.front().positionMs == 286.0 && from(noneRows) == "engine",
          "with no cue a DJ set anywhere, Engine's main cue goes along as before");
    check(from({row("rekordbox", {}), row("engine", {})}).empty() && takes({row("rekordbox", {})}).empty(),
          "no library with a cue: none taken, from none");
    // Engine's real cues at a guess, rekordbox's only junk: Engine's are
    // the only cues a DJ set, taken (the track then goes to no Engine
    // library), and so not said to stay behind.
    CuePoint guessed = hot(2, 30000.0);
    guessed.guessedRateOf = "file";
    const std::vector<seabass::domain::CatalogRowRef> guessRows = {row("rekordbox", {hot(1, 7.0)}),
                                                                   row("engine", {guessed})};
    check(from(guessRows) == "engine" && !behind(guessRows),
          "Engine's cues at a guess are taken over rekordbox's stray one, and do not stay behind");
    // And beside rekordbox's real cues they stay behind, rekordbox's taken.
    const std::vector<seabass::domain::CatalogRowRef> realRows = {row("rekordbox", djs), row("engine", {guessed})};
    check(from(realRows) == "rekordbox" && behind(realRows),
          "Engine's cues at a guess stay behind where rekordbox's are taken");
    require(failed == 0, "rekordbox's hot cues over Engine's untouched main cue: " + std::to_string(failed) + " failed");
    std::cout << "rekordbox's hot cues go along over Engine's untouched main cue OK\n";
}

// Engine's main cue told apart by its row (#465): as its analysis set it,
// it is none a DJ set wherever it lies; set by hand, it is one even in the
// first second. Where the row cannot tell, by its place.
void mainCueToldByItsRow()
{
    using seabass::domain::CuePoint;
    using seabass::domain::CatalogRowRef;
    const auto hot = [](int pad, double ms) {
        CuePoint at;
        at.kind = CuePoint::Kind::Hot;
        at.hotCueNumber = pad;
        at.positionMs = ms;
        return at;
    };
    const auto mainCue = [](double ms) {
        CuePoint at;
        at.kind = CuePoint::Kind::Memory;
        at.positionMs = ms;
        return at;
    };
    const std::vector<CuePoint> djs = {hot(1, 32000.0), hot(2, 64000.0)};
    const auto trackOf = [&](double mainCueMs) {
        seabass::domain::Track track;
        track.catalogRows = {CatalogRowRef{"rekordbox", "1", djs}, CatalogRowRef{"engine", "7", {mainCue(mainCueMs)}}};
        return track;
    };
    const auto told = [](std::optional<bool> answer) {
        return EngineMainCueUntouched([answer](const CatalogRowRef &row) -> std::optional<bool> {
            return row.format == "engine" && row.sourceId == "7" ? answer : std::nullopt;
        });
    };
    int failed = 0;
    const auto check = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAILED: " << what << "\n";
            ++failed;
        }
    };
    const auto fromWith = [&](double ms, std::optional<bool> answer) {
        return cuesTakenFrom(trackOf(ms), told(answer));
    };
    check(fromWith(1400.0, true) == "rekordbox", "an untouched main cue at 1.4 s keeps no hot cues of rekordbox's away");
    check(fromWith(40000.0, true) == "rekordbox", "nor one at 40 s");
    check(cuesToTake(trackOf(1400.0), told(true)).size() == djs.size()
              && cuesToTake(trackOf(1400.0), told(true)).front().kind == CuePoint::Kind::Hot, "rekordbox's hot cues are taken, no main cue with them");
    check(fromWith(40000.0, false) == "engine", "a main cue set by hand at 40 s is Engine's cue: Engine's go along");
    // In the first second, one set by hand is junk to Engine's row writer
    // (createEngineTrack()), which would write neither it nor rekordbox's:
    // a cue that is not written decides nothing.
    check(fromWith(500.0, false) == "rekordbox", "one set by hand in the first second keeps no hot cues away");
    check(fromWith(1400.0, std::nullopt) == "engine" && fromWith(286.0, std::nullopt) == "rekordbox",
          "where the row cannot tell, by its place as before");
    check(!engineCuesStayBehind(trackOf(1400.0), told(true)), "nothing said to stay behind");
    // An untouched main cue placed at a guess is no cue to miss either.
    {
        seabass::domain::Track guessed = trackOf(1400.0);
        guessed.catalogRows[1].cues.front().guessedRateOf = "file";
        check(!engineCuesStayBehind(guessed, told(true)),
              "an untouched main cue at a guessed rate is not said to stay behind");
        check(engineCuesStayBehind(guessed, told(false)), "one set by hand at a guessed rate is");
    }
    // "Ignore cues at 0:00" off: a cue in the first second is one, but an
    // untouched main cue there still is not.
    seabass::domain::MatchingPolicy::set(seabass::domain::MatchingPolicy::DefaultExactMatchSeconds,
                                         seabass::domain::MatchingPolicy::DefaultCompareAudioSeconds, false);
    check(fromWith(286.0, true) == "rekordbox", "with the setting off, an untouched main cue at 286 ms is none");
    check(fromWith(286.0, std::nullopt) == "engine", "with the setting off and no answer, by its place: Engine's");
    check(fromWith(286.0, false) == "engine", "with the setting off, one set by hand there is Engine's");
    check(fromWith(500.0, false) == "engine", "with the setting off, one set by hand at 500 ms is Engine's");
    seabass::domain::MatchingPolicy::reset();
    require(failed == 0, "Engine's main cue told by its row: " + std::to_string(failed) + " failed");
    std::cout << "Engine's main cue told by its row OK\n";
}

}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    places();
    disagreement();
    copyWithoutAsking();
    alikeBecomesAQuestion();
    alikeWithoutAFile();
    twinsRefused();
    aFolderIsNoTwin();
    otherTitlesLeftAside();
    entriesOfOnePosition();
    newNameUnreadableSaysWhy();
    librariesAsThePageNamesThem();
    semicolonsOffered();
    theTemposThatDiffer();
    cuesOfTheLibraryThatPlacesThem();
    rekordboxHotCuesOverEnginesUntouchedMainCue();
    namesUnreadSaid();
    unreadFieldsSaid();
    mainCueToldByItsRow();
    return 0;
}
