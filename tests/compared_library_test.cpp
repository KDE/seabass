// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// One library of a stick as Update Backup Stick compares it (#348): what could
// not be read is marked, never left to read as empty.

#include "application/use_cases/compared_library.hpp"

#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using namespace seabass;
using application::PlaylistNode;
using application::comparedLibrary;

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

domain::Track row(const std::string &path)
{
    domain::Track track;
    track.filePath = path;
    return track;
}

domain::Track in(domain::Track track, std::uint32_t id, int position)
{
    domain::PlaylistMembership membership;
    membership.playlistId = id;
    membership.position = position;
    membership.name = "any";
    track.playlists.push_back(membership);
    return track;
}

void fields()
{
    domain::Track track = row("/B/Contents/x.mp3");
    track.rating = 4;
    track.comment = "good";
    track.genre = "House";
    track.title = "Title";
    track.artist = "Artist";
    track.album = "Album";
    track.key = "Fm";
    domain::CuePoint cue;
    cue.positionMs = 1000;
    track.cues = {cue};
    const auto library = comparedLibrary({track, row("/B/Contents/x.mp3")}, {}, "/B");
    check(library.rows.size() == 2, "each row by itself, not one per file");
    const domain::ComparedRow &read = library.rows.front();
    check(read.place == "/contents/x.mp3" && read.rating == 4 && read.comment == "good" && read.genre == "House" && read.cues.size() == 1,
          "the row's own fields");
    check(read.title == "Title" && read.artist == "Artist" && read.album == "Album" && read.key == "Fm" && !read.namesUnread, "and its names");
    check(!read.cuesUnread && !read.genreUnread && !library.someRowsUnplaced && !library.playlistsUnread, "all read");
    check(!read.grid && !read.waveforms && !read.gridUnread && !read.waveformsUnread, "grid and waveforms not looked at");
}

void cuesNotRead()
{
    const auto unread = [](const std::function<void(domain::Track &)> &make) {
        domain::Track track = row("/B/x.mp3");
        make(track);
        return comparedLibrary({track}, {}, "/B").rows.front().cuesUnread;
    };
    check(unread([](domain::Track &t) { t.cuesDamaged = true; }), "damaged cues");
    check(unread([](domain::Track &t) { t.cueFileMissing = true; }), "the cue file is not there");
    check(unread([](domain::Track &t) { t.cueLists = domain::Track::CueListsCheck::Unreadable; }), "a list that cannot be read");
    check(!unread([](domain::Track &t) { t.cueLists = domain::Track::CueListsCheck::Disagree; }), "lists that differ are read");
    check(unread([](domain::Track &t) { t.cueRateUnverified = true; t.cues.resize(1); }), "a rate not known");
    check(!unread([](domain::Track &t) { t.cueRateUnverified = true; }), "a rate not known, and no cue");
    check(unread([](domain::Track &t) { t.cues.resize(1); t.cues[0].guessedRateOf = "x"; }), "a cue placed at a guess");
    domain::Track track = row("/B/x.mp3");
    track.genreUnread = true;
    check(comparedLibrary({track}, {}, "/B").rows.front().genreUnread, "a genre not read");
    track.namesUnread = true;
    check(comparedLibrary({track}, {}, "/B").rows.front().namesUnread, "an artist not read");
}

void rowsWithoutAPlace()
{
    domain::Track noPath = row("");
    noPath.pathUnread = true;
    const auto unread = comparedLibrary({in(noPath, 1, 0)}, {{{"One"}, false, 1}}, "/B");
    check(unread.rows.empty() && unread.someRowsUnplaced && unread.playlists[0].membersUnread, "a path not read");
    check(comparedLibrary({row("/elsewhere/x.mp3")}, {}, "/B").someRowsUnplaced, "a path off the stick");
    domain::Track stream = row("/B/cache/x");
    stream.streamingSource = "TIDAL";
    const auto streaming = comparedLibrary({in(stream, 1, 0)}, {{{"One"}, false, 1}}, "/B");
    check(streaming.rows.empty() && !streaming.someRowsUnplaced && streaming.playlists[0].someStreaming
              && !streaming.playlists[0].membersUnread,
          "a streaming track");
    const auto mixed = comparedLibrary({in(stream, 1, 0), in(row("/B/a.mp3"), 1, 1)}, {{{"One"}, false, 1}}, "/B");
    check(mixed.playlists[0].someStreaming && !mixed.playlists[0].membersUnread
              && mixed.playlists[0].members == std::vector<std::string>{"/a.mp3"},
          "the rest of a playlist with one is read");
}

void playlists()
{
    const std::vector<PlaylistNode> nodes = {{{"F"}, true, 1}, {{"F", "AC/DC"}, false, 2}, {{"F", "Same"}, false, 3}, {{"F", "Same"}, false, 4}};
    const auto library = comparedLibrary({in(row("/B/b.mp3"), 2, 1), in(in(row("/B/a.mp3"), 2, 0), 4, 0)}, nodes, "/B");
    check(library.playlists.size() == 4 && library.playlists[0].folder && library.playlists[0].members.empty(), "folders and empty ones too");
    check(library.playlists[1].titles == std::vector<std::string>{"F", "AC/DC"}
              && library.playlists[1].members == std::vector<std::string>{"/a.mp3", "/b.mp3"},
          "members in their order");
    check(library.playlists[2].members.empty() && library.playlists[3].members.size() == 1, "two of one name, told apart by id");
    check(!library.playlistsUnread && !library.playlists[3].membersUnread, "all read");

    check(comparedLibrary({in(row("/B/a.mp3"), 2, -1)}, nodes, "/B").playlists[1].membersUnread, "a position not known");
    check(comparedLibrary({in(row("/B/a.mp3"), 9, 0)}, nodes, "/B").playlistsUnread, "in a playlist that is not listed");

    domain::Track byName = in(row("/B/a.mp3"), 0, 0);
    byName.playlists[0].titles = {"F", "AC/DC"};
    check(comparedLibrary({byName}, nodes, "/B").playlists[1].members.size() == 1, "no id: by its titles");
    byName.playlists[0].titles = {"F", "Same"};
    const auto either = comparedLibrary({byName}, nodes, "/B");
    check(either.playlists[2].membersUnread && either.playlists[3].membersUnread && either.playlists[2].members.empty(), "no id, and two of that name");
    domain::Track top = in(row("/B/a.mp3"), 0, 0);
    top.playlists[0].name = "F";
    check(comparedLibrary({top}, nodes, "/B").playlists[0].members.size() == 1, "no id and no titles: the name");
}

}  // namespace

int main()
{
    fields();
    cuesNotRead();
    rowsWithoutAPlace();
    playlists();
    if (failures == 0) {
        std::cout << "compared_library_test passed\n";
    }
    return failures == 0 ? 0 : 1;
}
