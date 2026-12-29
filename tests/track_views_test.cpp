// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Browse's "Artists" and "Albums" (#554), made of the tracks' tags: which
// tracks are one artist or one album, the order of the names and of what they
// list, what a filter finds, and what a library of 30,000 tracks costs.

#include <algorithm>
#include <chrono>
#include <iostream>
#include <string>
#include <vector>

#include "gui/track_views.hpp"

using seabass::domain::Track;
using seabass::gui::makeTrackViews;
using seabass::gui::TrackView;
using seabass::gui::TrackViews;

namespace
{

int failures = 0;

void same(const std::string &got, const std::string &wanted, const std::string &what)
{
    if (got != wanted) {
        ++failures;
        std::cerr << "FAIL " << what << "\n  got    " << got << "\n  wanted " << wanted << "\n";
    }
}

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL " << what << "\n";
    }
}

Track track(const std::string &id, const std::string &artist, const std::string &album, const std::string &path = {},
            const std::string &albumArtist = {})
{
    Track t;
    t.sourceId = id;
    t.title = "Title " + id;
    t.artist = artist;
    t.album = album;
    t.albumArtist = albumArtist;
    t.filePath = path;
    return t;
}

// What a folder holds: "Name: id id; Name: id".
std::string inside(const TrackViews &views, const QString &folder)
{
    std::string text;
    bool here = false;
    for (const TrackView &row : views.all()) {
        if (row.depth == 0) {
            here = row.name == folder;
            continue;
        }
        if (!here) {
            continue;
        }
        text += (text.empty() ? "" : "; ") + row.name.toStdString() + ":";
        for (const std::string &id : row.tracks) {
            text += " " + id;
        }
        check(row.count == static_cast<int>(row.tracks.size()), row.name.toStdString() + " counts its tracks");
    }
    return text;
}

std::string names(const TrackViews &views, const QStringList &keys)
{
    std::string text;
    for (const QString &key : keys) {
        const TrackView *row = views.find(key);
        text += (text.empty() ? "" : "|") + (row == nullptr ? std::string("?") : row->name.toStdString());
    }
    return text;
}

void artists()
{
    const TrackViews views = makeTrackViews({
        track("1", "beyonc\xC3\xA9", ""),           // composed
        track("2", "Beyonce\xCC\x81", ""),          // "e" and a combining accent
        track("3", " Beyonc\xC3\xA9 ", ""),         // blanks around it
        track("4", "Zed", ""),
        track("5", "", ""),
        track("6", std::string(" \0", 2), ""),
        track("7", "\xC3\x89milie", ""),            // sorts among the E
        track("8", "Eno", ""),
        track("9", "\xC3\x98rsted", ""),            // Ø among the O
        track("10", "Orbital", ""),
        track("11", "Pan", ""),
        track("12", "Orbital & Zed", ""),           // one name, as it is given
        track("13", "Beyonce", ""),                 // another name, no accent
    });
    same(inside(views, "Artists"),
         "Beyonce: 13; Beyonc\xC3\xA9: 1 2 3; \xC3\x89milie: 7; Eno: 8; Orbital: 10; Orbital & Zed: 12; "
         "\xC3\x98rsted: 9; Pan: 11; Zed: 4; No Artist: 5 6",
         "artists: case, accents and blanks");
    same(inside(views, "Albums"), "No Album: 1 2 3 4 5 6 7 8 9 10 11 12 13", "none of them on an album");
    check(views.all()[0].count == 9, "Artists counts the names, not the tracks without one");
    check(makeTrackViews({}).all().empty(), "no tracks, no entries");

    const TrackViews spelled = makeTrackViews({track("1", "ORBITAL", ""), track("2", "Orbital", ""),
                                               track("3", "Orbital", "")});
    same(inside(spelled, "Artists"), "Orbital: 1 2 3", "spelled as most tracks have it");
}

void albums()
{
    const std::string c = "/media/S/Contents/";
    // A compilation on a stick: rekordbox files each track under its artist.
    same(inside(makeTrackViews({track("1", "Ann", "Fabric 50", c + "Ann/Fabric 50/03 a.mp3"),
                                track("2", "Bob", "Fabric 50", c + "Bob/Fabric 50/01 b.mp3"),
                                track("3", "Cid", "Fabric 50", c + "Cid/Fabric 50/02 c.mp3"),
                                track("4", "Cid", "Fabric 50", c + "Cid/Fabric 50/04 c.mp3")}),
                "Albums"),
         "Fabric 50: 2 3 1 4", "a compilation is one album, in the order of its files");
    // The same with an artist folder that is no longer the tag's.
    same(inside(makeTrackViews({track("1", "AC/DC", "Hits", "/m/Engine Library/Music/AC_DC/Hits/1.mp3"),
                                track("2", "Bob", "Hits", "/m/Engine Library/Music/Bob/Hits/1.mp3")}),
                "Albums"),
         "Hits: 1 2", "Engine DJ's folders are the artists' too");
    // Two albums of one name by two artists.
    same(inside(makeTrackViews({track("1", "Queen", "Greatest Hits", c + "Queen/Greatest Hits/1.mp3"),
                                track("2", "Queen", "Greatest Hits", c + "Queen/Greatest Hits/2.mp3"),
                                track("3", "Queen feat. Bowie", "Greatest Hits", c + "Queen feat. Bowie/Greatest Hits/3.mp3"),
                                track("4", "ABBA", "greatest hits", c + "ABBA/Greatest Hits/1.mp3"),
                                track("5", "ABBA", "greatest hits", c + "ABBA/Greatest Hits/2.mp3")}),
                "Albums"),
         "greatest hits (ABBA): 4 5; Greatest Hits (Queen): 1 2 3", "two albums of one name, a guest among them");
    // The album's artist decides, whatever the folders say; a track that
    // lacks it goes with the others of its folder.
    same(inside(makeTrackViews({track("1", "Ann", "Mix", "/m/a/1.mp3", "DJ One"), track("2", "Bob", "Mix", "/m/b/2.mp3", "dj one"),
                                track("3", "Cid", "Mix", "/m/a/3.mp3", "DJ Two"), track("4", "Dan", "Mix", "/m/b/4.mp3")}),
                "Albums"),
         "Mix (DJ One): 1 2 4; Mix (DJ Two): 3", "told apart by the album's artist");
    // A music folder: a compilation has one folder, discs inside an album's
    // are the album.
    same(inside(makeTrackViews({track("1", "Ann", "Mix", "/m/One/Mix/CD1/1.mp3"), track("2", "Bob", "Mix", "/m/One/Mix/CD2/1.mp3"),
                                track("3", "Cid", "Mix", "/m/Two/Mix/1.mp3"), track("4", "Dan", "Mix", "/m/Two/Mix/2.mp3")}),
                "Albums"),
         "Mix (One/Mix): 1 2; Mix (Two/Mix): 3 4", "told apart by the folder");
    // A Windows path reads as any other, and a track without a file has none.
    same(inside(makeTrackViews({track("1", "Ann", "Mix", "E:\\Contents\\Ann\\Mix\\1.mp3"),
                                track("2", "Bob", "Mix", "E:\\Contents\\Bob\\Mix\\1.mp3"), track("3", "Tidal", "Else")}),
                "Albums"),
         "Else: 3; Mix: 1 2", "backslashes, and no file");
}

void order()
{
    const TrackViews views = makeTrackViews({track("1", "Ann", "Zoo", "/m/Zoo/02.mp3"), track("2", "Ann", "", "/m/loose.mp3"),
                                             track("3", "Ann", "Zoo", "/m/Zoo/01.mp3"), track("4", "Ann", "Bar", "/m/Bar/09.mp3")});
    same(inside(views, "Artists"), "Ann: 4 3 1 2", "album by album, file by file, then what is on none");
}

void listing()
{
    const TrackViews views = makeTrackViews({track("1", "Kalt\xC3\x96r", "Even"), track("2", "Bob", "Odd"), track("3", "", "Even")});
    const auto top = views.listed({}, {});
    same(names(views, top), "Artists|Albums", "closed to begin with");
    same(names(views, views.listed({top[0]}, {})), "Artists|Bob|Kalt\xC3\x96r|No Artist|Albums", "Artists open");
    same(names(views, views.listed(top, {})), "Artists|Bob|Kalt\xC3\x96r|No Artist|Albums|Even|Odd", "both open");
    same(names(views, views.listed({}, QString::fromUtf8("ALT\xC3\xB6"))), "Artists|Kalt\xC3\x96r",
         "a filter finds a name in a closed folder, case aside");
    same(names(views, views.listed({}, "o")), "Artists|Bob|No Artist|Albums|Odd", "in both");
    same(names(views, views.listed({}, "even")), "Albums|Even", "a folder without a match is left out");
    same(names(views, views.listed({top[0]}, "zzz")), "", "nothing matches");
    same(names(views, views.listed({}, "albums")), "", "the names are searched, not the entries");
    check(views.find("Even") == nullptr && views.find({}) == nullptr, "a playlist's name is no view's key");
    check(top[0].startsWith(TrackViews::Mark), "a key tells itself from a playlist's path");

    // Any depth: rekordbox's My Tags are a category's tags (#369).
    TrackViews tags;
    tags.openFolder("tags", "My Tags");
    tags.openFolder("1", "Genre");
    tags.addView("7", "House", {"1", "2"});
    tags.closeFolder();
    tags.openFolder("2", "Situation");
    tags.addView("8", "Warm Up", {"3"});
    tags.closeFolder();
    tags.closeFolder();
    const QString root = tags.all()[0].key;
    const QString genre = tags.all()[1].key;
    check(tags.all()[0].count == 2 && tags.all()[1].count == 1 && tags.all()[2].depth == 2, "folders in a folder");
    same(names(tags, tags.listed({}, {})), "My Tags", "closed");
    same(names(tags, tags.listed({genre}, {})), "My Tags", "what is open in a closed folder is not listed");
    same(names(tags, tags.listed({root}, {})), "My Tags|Genre|Situation", "one level");
    same(names(tags, tags.listed({root, genre}, {})), "My Tags|Genre|House|Situation", "two");
    same(names(tags, tags.listed({}, "warm")), "My Tags|Situation|Warm Up", "found with all that is above it");
}

// A save that changes a rating, a genre, a comment or the cues leaves the
// views what they were: that is how the sidebar is left alone.
void unchanged()
{
    std::vector<Track> tracks = {track("1", "Ann", "Even"), track("2", "Bob", "Odd")};
    const TrackViews before = makeTrackViews(tracks);
    tracks[0].rating = 4;
    tracks[0].genre = "Techno";
    tracks[1].comment = "changed";
    tracks[1].cues.push_back({});
    check(makeTrackViews(tracks) == before, "the same after a rating, a genre, a comment and a cue");
    tracks[1].artist = "Bo";
    check(!(makeTrackViews(tracks) == before), "another after an artist");
}

std::vector<Track> library(int count, int artistCount)
{
    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        // Every artist first, then the well known ones again and again.
        const int artist = i < artistCount ? i : (i * 7) % (artistCount / 4);
        const std::string name = (artist % 3 == 0 ? "\xC3\x89mile " : "Artist ") + std::to_string(artist);
        const std::string album = i % 11 == 0 ? "Greatest Hits" : "Album " + std::to_string(i % (artistCount * 3 / 2));
        tracks.push_back(track(std::to_string(i), name, album,
                               "/media/STICK/Contents/" + name + "/" + album + "/" + std::to_string(i) + ".mp3"));
    }
    return tracks;
}

double seconds(const std::vector<Track> &tracks, TrackViews &made)
{
    double best = 1e9;
    for (int run = 0; run < 3; ++run) {
        const auto start = std::chrono::steady_clock::now();
        made = makeTrackViews(tracks);
        best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
    return best;
}

void large()
{
    TrackViews views;
    const double small = seconds(library(3000, 800), views);
    const double big = seconds(library(30000, 8000), views);
    check(views.all()[0].count == 8000, "8000 artists");
    std::cout << "views of 3,000 tracks " << small * 1000 << " ms, of 30,000 " << big * 1000 << " ms\n";
    // Ten times the tracks; a slow machine alone is no failure.
    check(big < 1.0 || big < 30 * small, "30,000 tracks take no more than their share");

    const QStringList open = views.listed({}, {});
    const auto start = std::chrono::steady_clock::now();
    const QStringList all = views.listed(open, {});
    const QStringList found = views.listed({}, "1");
    const double listed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << all.size() << " rows and a filter's " << found.size() << " in " << listed * 1000 << " ms\n";
    check(all.size() == static_cast<qsizetype>(views.all().size()) && found.size() > 1000, "all of them, and those found");
    // Done on the GUI thread, for each letter typed.
    check(listed < 1.0 || listed < big, "listing them costs less than making them");
}

}  // namespace

int main()
{
    artists();
    albums();
    order();
    listing();
    unchanged();
    large();
    if (failures == 0) {
        std::cout << "all OK\n";
    }
    return failures == 0 ? 0 : 1;
}
