// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rules Export Playlist to Another Stick (#347) decides by, without a
// stick: a file's place under a stick's root and back (a drive's root
// "E:/" too, its letter in either case), the warning when the source
// stick's libraries hold other tracks in the playlist, when a missing
// track is copied without asking again, and the question a song alike
// on the other stick turns a copy into.

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "gui/edit/playlist_export_prepare.hpp"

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
    require(more == "This stick's libraries hold other tracks in the playlist (rekordbox 4, OneLibrary 5, Engine 4). "
                    "The export follows rekordbox.",
            "one more track in a library: each library's count and the one followed: " + more);

    const std::string empty = libraryDisagreement({{"rekordbox", four}, {"engine", {}}}, "rekordbox");
    require(empty.find("Engine 0") != std::string::npos, "a library with the playlist empty holds other tracks too");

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
    require(row.reason.find("file is not there") != std::string::npos, "the reason says B's file is gone");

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

}  // namespace

int main()
{
    places();
    disagreement();
    copyWithoutAsking();
    alikeBecomesAQuestion();
    alikeWithoutAFile();
    return 0;
}
