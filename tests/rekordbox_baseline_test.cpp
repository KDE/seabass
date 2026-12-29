// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::baselineFrom and the item keys of Sync after Rekordbox Export.
// The baseline is the B of a three-way merge, so a member out of order or
// a cue that arrives with a confident origin is a wrong proposal later.
// Every value below is pinned by hand from the input as written.

#include "domain/rekordbox_baseline.hpp"

#include "titled_playlists.hpp"

#include <cassert>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

using seabass::domain::baselineFrom;
using seabass::domain::nextBaseline;
using seabass::domain::BaselineGaps;
using seabass::domain::CuePoint;
using seabass::domain::ItemKey;
using seabass::domain::itemKey;
using seabass::domain::parseItemKey;
using seabass::domain::PlaylistInfo;
using seabass::domain::PlaylistMembership;
using seabass::domain::RekordboxBaseline;
using seabass::domain::ItemOrigin;
using seabass::domain::itemOrigin;
using seabass::domain::setItemOrigin;
using seabass::domain::settleItemOrigins;
using seabass::domain::Track;
using seabass::domain::ValueOrigin;

namespace
{

using Members = std::vector<std::string>;

const std::string StickRoot = "/media/X/";

// The test's own stand-ins for the infrastructure and application
// functions: strip the mount point, lowercase. Lowercasing makes the key
// visibly differ from the relative path, so a baseline that skips
// pathKeyOf fails.
std::string stickRelative(const std::string &filePath)
{
    return filePath.rfind(StickRoot, 0) == 0 ? filePath.substr(StickRoot.size()) : std::string();
}

std::string lowerKey(const std::string &path)
{
    std::string key = path;
    for (char &c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return key;
}

Track rekordboxTrack(const std::string &id, const std::string &relative, std::vector<PlaylistMembership> playlists)
{
    Track t;
    t.sourceId = id;
    t.format = "rekordbox";
    t.filePath = relative.empty() ? std::string() : StickRoot + relative;
    t.playlists = std::move(playlists);
    return t;
}

struct Input
{
    std::vector<Track> tracks;
    std::vector<PlaylistInfo> playlists;
};

Input sampleInput()
{
    Input in;
    in.playlists = {
        {"Techno", true, 10},
        {"Techno/Peak", false, 11},
        {"Techno/Warmup", false, 12},  // empty: no track names it
        {"Loose", false, 20},
        {"Lost/Child", false, 30, 0, {}, 0, {"Lost", "Child"}},  // "Lost" is in no PlaylistInfo
    };

    Track one = rekordboxTrack("101", "Contents/A/One.mp3",
                               {{"Techno/Peak", 2}, {"Loose", -1}, {"Lost/Child", 0}});
    one.analysisFile = "/PIONEER/USBANLZ/P001/0000ABCD/ANLZ0000.DAT";
    one.rating = 4;
    one.comment = "keep";
    one.bpm = 128.0;
    one.durationSeconds = 300.4567;
    one.cues = {
        CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
        CuePoint{CuePoint::Kind::Memory, 0, 500.5, "", ""},
    };

    Track two = rekordboxTrack("102", "Contents/B/Two.mp3",
                               {{"Techno/Peak", 0}, {"Loose", -1}, {"Techno", 0}, {"Gone", 4}});

    Track noPath = rekordboxTrack("103", "", {{"Loose", 0}});

    Track three = rekordboxTrack("abc", "Contents/C/Three.mp3",
                                 {{"Techno/Peak", 1}, {"Loose", 3}, {"Techno/Peak", 5}, {"Lost/Child", 0}});
    three.bpm = 174.0;

    in.tracks = {one, two, noPath, three};
    in.playlists = seabass::testing::titled(in.playlists);
    return in;
}

void testTracksCarriedWithUnknownOrigin()
{
    const Input in = sampleInput();
    BaselineGaps gaps;
    const RekordboxBaseline b = baselineFrom(in.tracks, in.playlists, 15132, stickRelative, lowerKey, &gaps);

    assert(b.pdbSequence == 15132);
    assert(b.engineUuid.empty());
    assert(b.recordedAtUnix == 0);
    assert(b.declined.empty());

    // Three of four: the row with no path is reported, not recorded.
    assert(b.tracks.size() == 3);
    assert(gaps.unkeyedTracks == Members{"103"});

    const auto &one = b.tracks[0];
    assert(one.pathKey == "contents/a/one.mp3");
    assert(one.stickRelativePath == "Contents/A/One.mp3");
    assert(one.analysisFile == "/PIONEER/USBANLZ/P001/0000ABCD/ANLZ0000.DAT");
    assert(one.pdbId == 101);
    assert(one.rating == 4);
    assert(one.ratingOrigin == ValueOrigin::Unknown);
    assert(one.comment == "keep");
    assert(one.bpm == 128.0);
    assert(one.durationMs == 300457);
    assert(one.cues.size() == 2);
    assert(one.cues[0].cue.kind == CuePoint::Kind::Hot);
    assert(one.cues[0].cue.hotCueNumber == 1);
    assert(one.cues[0].cue.positionMs == 1000.0);
    assert(one.cues[0].cue.color == "#FF0000");
    assert(one.cues[0].cue.comment == "drop");
    assert(one.cues[0].origin == ValueOrigin::Unknown);
    assert(one.cues[1].cue.kind == CuePoint::Kind::Memory);
    assert(one.cues[1].cue.positionMs == 500.5);
    assert(one.cues[1].origin == ValueOrigin::Unknown);

    const auto &two = b.tracks[1];
    assert(two.pathKey == "contents/b/two.mp3");
    assert(two.pdbId == 102);
    assert(!two.rating.has_value());
    assert(two.cues.empty());

    // A sourceId that is not a number has no pdb id, and is still kept.
    const auto &three = b.tracks[2];
    assert(three.pathKey == "contents/c/three.mp3");
    assert(three.pdbId == 0);
    assert(three.bpm == 174.0);
}

void testPlaylistsTreeAndOrder()
{
    const Input in = sampleInput();
    BaselineGaps gaps;
    const RekordboxBaseline b = baselineFrom(in.tracks, in.playlists, 1, stickRelative, lowerKey, &gaps);

    assert(b.playlists.size() == 5);

    const auto *techno = b.findPlaylist(10);
    assert(techno && techno->folder && techno->parentId == 0 && techno->path == "Techno");
    // The membership naming the folder is dropped and reported.
    assert(techno->members.empty());

    // By position: Two at 0, Three at 1, One at 2, Three again at 5.
    const auto *peak = b.findPlaylist(11);
    assert(peak && !peak->folder && peak->parentId == 10);
    assert((peak->members ==
            Members{"contents/b/two.mp3", "contents/c/three.mp3", "contents/a/one.mp3", "contents/c/three.mp3"}));

    // In the list though no track names it.
    const auto *warmup = b.findPlaylist(12);
    assert(warmup && warmup->parentId == 10 && warmup->members.empty());

    // Three at 3 first; One and Two (position -1) after it, in reader order.
    const auto *loose = b.findPlaylist(20);
    assert(loose && loose->parentId == 0);
    assert((loose->members == Members{"contents/c/three.mp3", "contents/a/one.mp3", "contents/b/two.mp3"}));

    // Equal positions keep reader order; an unknown parent leaves it at the top.
    const auto *child = b.findPlaylist(30);
    assert(child && child->parentId == 0);
    assert((child->members == Members{"contents/a/one.mp3", "contents/c/three.mp3"}));
    assert(gaps.orphanPlaylists == Members{"Lost/Child"});

    assert((gaps.unknownMemberships == Members{"102 in Techno", "102 in Gone"}));
}

// #324: a parent is the node the reader's parentId names. Two folders
// can share a title; looking the parent up by its spelled path put the
// second folder's playlist under the first.
void testParentByIdNotByPath()
{
    std::vector<PlaylistInfo> playlists = {
        {"X", true, 1, 0, "X", 0, {"X"}},
        {"X", true, 2, 0, "X", 1, {"X"}},
        {"X/P", false, 3, 2, "P", 0, {"X", "P"}},
        {"X/Q", false, 4, 1, "Q", 0, {"X", "Q"}},
    };
    BaselineGaps gaps;
    const RekordboxBaseline b = baselineFrom({}, playlists, 1, stickRelative, lowerKey, &gaps);
    const auto *p = b.findPlaylist(3);
    const auto *q = b.findPlaylist(4);
    assert(p && p->parentId == 2);
    assert(q && q->parentId == 1);
    assert(gaps.orphanPlaylists.empty());

    // A parent id no node has is an orphan, left at the top level.
    playlists = {{"Y/P", false, 5, 9, "P", 0, {"Y", "P"}}};
    gaps = {};
    const RekordboxBaseline orphan = baselineFrom({}, playlists, 1, stickRelative, lowerKey, &gaps);
    const auto *lost = orphan.findPlaylist(5);
    assert(lost && lost->parentId == 0);
    assert(gaps.orphanPlaylists == Members{"Y/P"});

    // Neither id nor titles: never put into the folder its path only reads
    // like.
    playlists = {{"Z", true, 6}, {"Z/P", false, 7}};
    gaps = {};
    const RekordboxBaseline unsaid = baselineFrom({}, playlists, 1, stickRelative, lowerKey, &gaps);
    assert(unsaid.findPlaylist(7)->parentId == 0 && gaps.orphanPlaylists.empty());
}

void testLookups()
{
    const Input in = sampleInput();
    const RekordboxBaseline b = baselineFrom(in.tracks, in.playlists, 1, stickRelative, lowerKey);

    const auto *three = b.findTrack("contents/c/three.mp3");
    assert(three && three->stickRelativePath == "Contents/C/Three.mp3");
    // Keys, not paths: the relative spelling finds nothing.
    assert(b.findTrack("Contents/C/Three.mp3") == nullptr);
    assert(b.findTrack("") == nullptr);

    assert(b.findPlaylist(99) == nullptr);
    const auto *warmup = b.findPlaylistByPath("Techno/Warmup");
    assert(warmup && warmup->id == 12);
    assert(b.findPlaylistByPath("Warmup") == nullptr);

    // Two rows for one file are both kept; the first is found.
    std::vector<Track> twice = {rekordboxTrack("1", "Contents/Same.mp3", {}),
                                rekordboxTrack("2", "Contents/SAME.mp3", {})};
    const RekordboxBaseline dup = baselineFrom(twice, {}, 1, stickRelative, lowerKey);
    assert(dup.tracks.size() == 2);
    assert(dup.findTrack("contents/same.mp3")->pdbId == 1);

    // Through the index too, as the rows change under it: a third row of
    // the key appended after a lookup leaves the first found; the first
    // erased, the second is; a copy finds its own rows; a key changed in
    // place is found once the index is told.
    RekordboxBaseline grown = dup;
    assert(grown.findTrack("contents/same.mp3") == &grown.tracks[0] && "a copy finds its own rows");
    grown.tracks.push_back(grown.tracks[1]);
    grown.tracks.back().pdbId = 3;
    assert(grown.findTrack("contents/same.mp3")->pdbId == 1);
    assert((grown.trackRowsOf("contents/same.mp3") == std::vector<std::size_t>{0, 1, 2}));
    grown.tracks.erase(grown.tracks.begin());
    assert(grown.findTrack("contents/same.mp3")->pdbId == 2);
    grown.tracks[0].pathKey = "contents/other.mp3";
    grown.trackIndex.invalidate();
    assert(grown.findTrack("contents/other.mp3") && grown.findTrack("contents/other.mp3")->pdbId == 2);
    assert(grown.findTrack("contents/same.mp3")->pdbId == 3);
    assert(grown.findTrack("contents/none.mp3") == nullptr && grown.trackRowsOf("contents/none.mp3").empty());
}

void testItemKeys()
{
    using seabass::domain::commentItemKey;
    using seabass::domain::cueItemKey;
    using seabass::domain::memberItemKey;
    using seabass::domain::orderItemKey;
    using seabass::domain::playlistItemKey;
    using seabass::domain::ratingItemKey;
    using seabass::domain::trackItemKey;

    // The spellings, pinned: these end up in the baseline file.
    const std::string path = "contents/a:b/one.mp3";  // a ':' inside the path stays intact
    assert(trackItemKey(path) == "track:contents/a:b/one.mp3");
    assert(playlistItemKey(11) == "playlist:11");
    assert(memberItemKey(11, path) == "member:11:contents/a:b/one.mp3");
    assert(orderItemKey(11) == "order:11");
    assert(ratingItemKey(path) == "rating:contents/a:b/one.mp3");
    assert(commentItemKey(path) == "comment:contents/a:b/one.mp3");
    assert(cueItemKey(path, CuePoint{CuePoint::Kind::Hot, 3, 1234.0, "", ""}) == "cue:hot:3:contents/a:b/one.mp3");
    assert(cueItemKey(path, CuePoint{CuePoint::Kind::Memory, 0, 500.5, "", ""}) ==
           "cue:memory:501:contents/a:b/one.mp3");
    CuePoint loop{CuePoint::Kind::Memory, 0, 2000.4, "", ""};
    loop.isLoop = true;
    loop.loopEndMs = 4000.0;
    assert(cueItemKey(path, loop) == "cue:loop:2000:contents/a:b/one.mp3");
    // A hot loop is named by its pad, like a hot cue.
    CuePoint hotLoop{CuePoint::Kind::Hot, 2, 100.0, "", ""};
    hotLoop.isLoop = true;
    assert(cueItemKey(path, hotLoop) == "cue:hot:2:contents/a:b/one.mp3");

    // Round trip, every kind.
    auto key = [&](ItemKey::Kind kind) {
        ItemKey k;
        k.kind = kind;
        k.pathKey = path;
        return k;
    };
    std::vector<ItemKey> keys = {key(ItemKey::Kind::Track), key(ItemKey::Kind::Rating), key(ItemKey::Kind::Comment)};
    ItemKey playlist;
    playlist.kind = ItemKey::Kind::Playlist;
    playlist.playlistId = 4294967295u;
    keys.push_back(playlist);
    ItemKey order;
    order.kind = ItemKey::Kind::Order;
    order.playlistId = 7;
    keys.push_back(order);
    ItemKey member = key(ItemKey::Kind::Member);
    member.playlistId = 7;
    keys.push_back(member);
    ItemKey hot = key(ItemKey::Kind::HotCue);
    hot.pad = 8;
    keys.push_back(hot);
    ItemKey memory = key(ItemKey::Kind::MemoryCue);
    memory.positionMs = 0;
    keys.push_back(memory);
    ItemKey memoryLoop = key(ItemKey::Kind::MemoryLoop);
    memoryLoop.positionMs = 359999;
    keys.push_back(memoryLoop);
    for (const auto &k : keys) {
        const auto parsed = parseItemKey(itemKey(k));
        assert(parsed && *parsed == k);
    }
    assert(itemKey(playlist) == "playlist:4294967295");

    // What the grammar does not produce.
    for (const std::string bad : {"", "track", "track:", "playlist:", "playlist:12x", "playlist:-1",
                                  "playlist:4294967296", "member:7", "member:x:a.mp3", "member:7:", "rating:",
                                  "cue:hot:0:a.mp3", "cue:hot:1", "cue:hot:a:a.mp3", "cue:memory:12:",
                                  "cue:side:1:a.mp3", "folder:a.mp3", "order:", "order:7:a.mp3",
                                  "order:x"}) {
        if (parseItemKey(bad)) {
            std::cerr << "parsed what it should refuse: " << bad << "\n";
            assert(false);
        }
    }
}

// nextBaseline: the stick as Seabass last recorded it, and rekordbox as
// it is now after an export that changed track One's rating, comment and
// cues, rated Two, added Three, renamed "Peak", deleted "Warmup" and
// created "New".
struct NextInput
{
    RekordboxBaseline previous;
    std::vector<Track> now;
    std::vector<PlaylistInfo> playlists;
};

const std::string One = "contents/a/one.mp3";
const std::string Two = "contents/b/two.mp3";
const std::string Three = "contents/c/three.mp3";

NextInput nextInput()
{
    NextInput in;
    Track one = rekordboxTrack("1", "Contents/A/One.mp3", {{"Peak", 0}});
    one.rating = 3;
    one.comment = "old";
    one.cues = {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", ""}, CuePoint{CuePoint::Kind::Memory, 0, 500.0, "", ""}};
    Track two = rekordboxTrack("2", "Contents/B/Two.mp3", {{"Peak", 1}, {"Warmup", 0}});
    in.previous = baselineFrom({one, two}, {{"Peak", false, 11}, {"Warmup", false, 12}}, 100, stickRelative,
                               lowerKey);
    in.previous.engineUuid = "uuid-1";
    in.previous.tracks[0].cues[0].origin = ValueOrigin::Seabass;    // a pad Seabass synced
    in.previous.tracks[0].cues[1].origin = ValueOrigin::Rekordbox;  // the export's memory cue
    in.previous.tracks[1].ratingOrigin = ValueOrigin::Rekordbox;
    in.previous.declined = {{"rating:" + Two, "h-old"}, {"comment:" + Three, "h-stale"}};

    Track oneNow = rekordboxTrack("1", "Contents/A/One.mp3", {{"Peak Time", 1}});
    oneNow.rating = 5;
    oneNow.comment = "new";
    oneNow.cues = {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#00FF00", ""},
                   CuePoint{CuePoint::Kind::Hot, 2, 2000.0, "", ""}};
    Track twoNow = rekordboxTrack("2", "Contents/B/Two.mp3", {{"Peak Time", 0}});
    twoNow.rating = 2;
    Track threeNow = rekordboxTrack("3", "Contents/C/Three.mp3", {{"Peak Time", 2}, {"New", 0}});
    in.now = {oneNow, twoNow, threeNow};
    in.playlists = {{"Peak Time", false, 11}, {"New", false, 13}};
    return in;
}

void testNextBaseline()
{
    const NextInput in = nextInput();
    const std::set<std::string> offered = {
        "track:" + Three,  "playlist:11", "playlist:12", "playlist:13", "member:11:" + Three,
        "member:13:" + Three, "rating:" + One, "comment:" + One, "cue:hot:2:" + One, "cue:memory:500:" + One,
        "rating:" + Two,
    };
    const std::set<std::string> applied = {"track:" + Three, "playlist:11", "member:11:" + Three, "rating:" + One,
                                           "cue:hot:2:" + One};
    const std::map<std::string, std::string> declined = {{"comment:" + One, "h1"}, {"playlist:12", "h2"}};
    const RekordboxBaseline next =
        nextBaseline(&in.previous, in.now, in.playlists, 200, offered, applied, declined, stickRelative, lowerKey);

    assert(next.pdbSequence == 200);
    assert(next.engineUuid == "uuid-1");
    assert(next.tracks.size() == 3);

    const auto &one = *next.findTrack(One);
    assert(one.rating == 5 && "applied: rekordbox's value now");
    assert(one.ratingOrigin == ValueOrigin::Unknown && "a new value carries no origin");
    assert(one.comment == "old" && "declined: the previous value");
    // The pad that did not move keeps Seabass's origin (its colour changed,
    // which does not make it another cue); the applied pad is rekordbox's
    // now; the memory cue rekordbox dropped, unresolved, is put back with
    // the export's origin, after the cues of the read.
    assert(one.cues.size() == 3);
    assert(one.cues[0].cue.hotCueNumber == 1 && one.cues[0].cue.color == "#00FF00"
           && one.cues[0].origin == ValueOrigin::Seabass);
    assert(one.cues[1].cue.hotCueNumber == 2 && one.cues[1].cue.positionMs == 2000.0
           && one.cues[1].origin == ValueOrigin::Unknown);
    assert(one.cues[2].cue.kind == CuePoint::Kind::Memory && one.cues[2].cue.positionMs == 500.0
           && one.cues[2].origin == ValueOrigin::Rekordbox);

    const auto &two = *next.findTrack(Two);
    assert(!two.rating && two.ratingOrigin == ValueOrigin::Rekordbox && "unresolved: the previous value and origin");
    assert(next.findTrack(Three) && "the added track is there");

    // "Peak" renamed (applied) with rekordbox's order; "New" (unresolved)
    // taken out; "Warmup" (declined delete) put back, with its track, after
    // them.
    assert(next.playlists.size() == 2);
    assert(next.playlists[0].id == 11 && next.playlists[0].path == "Peak Time");
    assert((next.playlists[0].members == Members{Two, One, Three}));
    assert(next.playlists[1].id == 12 && next.playlists[1].path == "Warmup" && next.playlists[1].members == Members{Two});
    assert(!next.findPlaylist(13));

    // The two new declines, and the earlier decline of an item kept again;
    // the stale one of an item not kept is dropped.
    assert((next.declined
            == std::map<std::string, std::string>{
                {"comment:" + One, "h1"}, {"playlist:12", "h2"}, {"rating:" + Two, "h-old"}}));

    // Everything level or applied: rekordbox now, origins carried.
    const RekordboxBaseline level =
        nextBaseline(&in.previous, in.now, in.playlists, 200, {}, {}, {}, stickRelative, lowerKey);
    assert(level.tracks.size() == 3 && level.playlists.size() == 2 && level.declined.empty());
    assert(level.findTrack(One)->cues.size() == 2 && level.findTrack(Two)->rating == 2);

    // Cues that could not be read (#263): the previous record's, and with
    // none the track is not recorded.
    {
        auto now = in.now;
        for (auto &track : now) {
            track.cues.clear();
            track.cuesDamaged = true;
        }
        const RekordboxBaseline unread =
            nextBaseline(&in.previous, now, in.playlists, 200, {}, {}, {}, stickRelative, lowerKey);
        assert(!in.previous.findTrack(One)->cues.empty());
        assert(unread.findTrack(One)->cues.size() == in.previous.findTrack(One)->cues.size());
        assert(nextBaseline(nullptr, now, in.playlists, 200, {}, {}, {}, stickRelative, lowerKey).tracks.empty());
    }

    // No previous baseline: a kept item was absent from it, so it is
    // taken out.
    const RekordboxBaseline first = nextBaseline(nullptr, in.now, in.playlists, 200, {"track:" + Three, "rating:" + Two},
                                                 {}, {}, stickRelative, lowerKey);
    assert(first.tracks.size() == 2 && !first.findTrack(Three));
    assert(!first.findTrack(Two)->rating && first.engineUuid.empty());
    std::cout << "nextBaseline (applied advance, declined and unresolved keep, x entries, origins) OK\n";
}

void testKeepMemberOrder()
{
    const NextInput in = nextInput();
    RekordboxBaseline next = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
    assert((next.findPlaylist(11)->members == Members{Two, One, Three}));
    // One sat first in "Peak": taken out of next's list and put back at 0.
    seabass::domain::keepPreviousItems(next, &in.previous, {"member:11:" + One, "not a key"});
    assert((next.findPlaylist(11)->members == Members{One, Two, Three}));
    // Three was in no previous list: taken out.
    seabass::domain::keepPreviousItems(next, &in.previous, {"member:11:" + Three});
    assert((next.findPlaylist(11)->members == Members{One, Two}));
    std::cout << "keepPreviousItems (member order) OK\n";
}

void testKeepOrder()
{
    const NextInput in = nextInput();
    RekordboxBaseline next = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
    assert((next.findPlaylist(11)->members == Members{Two, One, Three}));
    // The order of a playlist: the members the previous record has go
    // back to its order, in the places they take in next; a member it
    // lacks keeps its place, and no member comes or goes.
    seabass::domain::keepPreviousItems(next, &in.previous, {"order:11"});
    assert((next.findPlaylist(11)->members == Members{One, Two, Three}));
    {
        RekordboxBaseline moved = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
        for (auto &p : moved.playlists) {
            if (p.id == 11) {
                p.members = {Three, Two, One};
            }
        }
        seabass::domain::keepPreviousItems(moved, &in.previous, {"order:11"});
        assert((moved.findPlaylist(11)->members == Members{Three, One, Two}));
    }
    // A playlist the previous record lacks, or no previous record: no
    // order was recorded, so next's stands.
    RekordboxBaseline fresh = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
    seabass::domain::keepPreviousItems(fresh, &in.previous, {"order:13"});
    seabass::domain::keepPreviousItems(fresh, nullptr, {"order:11"});
    assert((fresh.findPlaylist(11)->members == Members{Two, One, Three}));
    assert((fresh.findPlaylist(13)->members == Members{Three}));
    // Through nextBaseline: an order offered and not applied keeps the
    // previous order, and every member of now.
    const RekordboxBaseline kept = nextBaseline(&in.previous, in.now, in.playlists, 200, {"order:11"}, {}, {},
                                                stickRelative, lowerKey);
    assert((kept.findPlaylist(11)->members == Members{One, Two, Three}));
    std::cout << "keepPreviousItems (a playlist's order, its members left alone) OK\n";
}

// #570: a deleted playlist left open is recorded with its tracks, without the
// one the same save took out of both libraries.
void testDeletedPlaylistLeftOpen()
{
    NextInput in = nextInput();
    for (auto &playlist : in.previous.playlists) {
        if (playlist.id == 12) {
            playlist.members = {Two, One};
        }
    }
    std::erase_if(in.now, [](const Track &track) { return track.sourceId == "1"; });
    const std::set<std::string> offered{"playlist:12", "track:" + One};
    const auto next = [&](const std::set<std::string> &applied) {
        return nextBaseline(&in.previous, in.now, in.playlists, 200, offered, applied, {}, stickRelative, lowerKey);
    };
    const RekordboxBaseline open = next({});
    assert(open.findTrack(One) && open.findPlaylist(12) && (open.findPlaylist(12)->members == Members{Two, One}));
    // Put back by the save itself, after the page settled who added what:
    // that comes back with the tracks. So too where the id is a folder by now.
    setItemOrigins(in.previous, {{seabass::domain::memberItemKey(12, One), ItemOrigin::Seabass}, {seabass::domain::memberItemKey(12, Two), ItemOrigin::Unknown}});
    for (const bool folder : {false, true}) {
        RekordboxBaseline stopped = in.previous;
        std::erase_if(stopped.playlists, [](const seabass::domain::BaselinePlaylist &playlist) { return playlist.id == 12; });
        if (folder) {
            stopped.playlists.push_back(seabass::domain::BaselinePlaylist{12, 0, true, "Folder", {}});
        }
        std::erase_if(stopped.declined, [](const auto &entry) { return seabass::domain::isItemOriginKey(entry.first); });
        keepPreviousItems(stopped, &in.previous, {"playlist:12"});
        assert(stopped.findPlaylist(12) && !stopped.findPlaylist(12)->folder);
        assert(itemOrigin(stopped, seabass::domain::memberItemKey(12, One)) == ItemOrigin::Seabass);
        assert(itemOrigin(stopped, seabass::domain::memberItemKey(12, Two)) == ItemOrigin::Unknown);
    }
    const RekordboxBaseline removed = next({"track:" + One});
    assert(!removed.findTrack(One) && removed.findPlaylist(12) && removed.findPlaylist(12)->members == Members{Two});
    std::cout << "a deleted playlist left open keeps its tracks in the record (#570) OK\n";
}

// #99: rekordbox gave "Warmup"'s id 12 to a new playlist, "Fresh",
// holding Three. The planner's key for the old playlist is its own,
// outside the file's grammar; among kept keys it makes the record read
// the previous one without "Warmup", so a create left out records no
// playlist 12 at all rather than "Warmup" again. A record that already
// holds "Fresh" under 12 (a save retried) is read as it is.
void testReusedPlaylistKey()
{
    using seabass::domain::keepPreviousItems;
    using seabass::domain::parseReusedPlaylistItemKey;
    using seabass::domain::reusedPlaylistItemKey;
    const std::string reused = reusedPlaylistItemKey(12, "Warmup");
    assert(reused == "reused:12:Warmup");
    assert(!parseItemKey(reused) && "outside the file's grammar");
    const auto parsed = parseReusedPlaylistItemKey(reused);
    assert(parsed && parsed->id == 12 && parsed->recordedPath == "Warmup");
    const auto colon = parseReusedPlaylistItemKey(reusedPlaylistItemKey(7, "Sets: 2026/Peak"));
    assert(colon && colon->id == 7 && colon->recordedPath == "Sets: 2026/Peak");
    for (const std::string bad : {"", "reused", "reused:", "reused:12", "reused:12:", "reused:x:Warmup",
                                  "reused:-1:Warmup", "playlist:12", "member:12:Warmup"}) {
        assert(!parseReusedPlaylistItemKey(bad));
    }

    const NextInput in = nextInput();
    Track threeNow = rekordboxTrack("3", "Contents/C/Three.mp3", {{"Fresh", 0}});
    const std::vector<Track> now = {in.now[0], in.now[1], threeNow};
    const std::vector<PlaylistInfo> playlists = {{"Peak Time", false, 11}, {"Fresh", false, 12}};
    const auto fresh = [&] { return baselineFrom(now, playlists, 200, stickRelative, lowerKey); };
    assert(fresh().findPlaylist(12)->path == "Fresh");

    // The create of "Fresh" and its member left out. Without the key the
    // old playlist comes back under the id; with it, nothing does.
    {
        RekordboxBaseline next = fresh();
        keepPreviousItems(next, &in.previous, {"playlist:12", "member:12:" + Three});
        assert(next.findPlaylist(12) && next.findPlaylist(12)->path == "Warmup");
    }
    {
        RekordboxBaseline next = fresh();
        keepPreviousItems(next, &in.previous, {"playlist:12", "member:12:" + Three, "order:12", reused});
        assert(!next.findPlaylist(12) && "neither item of the id");
        assert(next.findPlaylist(11) && next.tracks.size() == 3 && "nothing else touched");
    }
    // Its member left out, the create landed: "Fresh" without Three, and
    // nothing of "Warmup" (Two) put back under it.
    {
        RekordboxBaseline next = fresh();
        keepPreviousItems(next, &in.previous, {"member:12:" + Three, "member:12:" + Two, reused});
        assert(next.findPlaylist(12)->path == "Fresh" && next.findPlaylist(12)->members.empty());
    }
    // A retry: the record on the stick already holds "Fresh" under 12.
    {
        RekordboxBaseline retried = fresh();
        RekordboxBaseline next = fresh();
        for (auto &p : next.playlists) {
            if (p.id == 12) {
                p.path = "Elsewhere";
                p.members.clear();
            }
        }
        keepPreviousItems(next, &retried, {"playlist:12", "member:12:" + Three, reused});
        assert(next.findPlaylist(12)->path == "Fresh" && (next.findPlaylist(12)->members == Members{Three}));
    }

    // Through nextBaseline: the old playlist's delete declined, the create
    // declined. No playlist 12, and only the create's decline recorded:
    // the plan's key never reaches the x lines.
    const RekordboxBaseline next =
        nextBaseline(&in.previous, now, playlists, 200, {"playlist:12", "member:12:" + Three, reused}, {},
                     {{"playlist:12", "h-create"}, {reused, "h-delete"}}, stickRelative, lowerKey);
    assert(!next.findPlaylist(12));
    assert(next.declined.count("playlist:12") == 1 && !next.declined.count(reused));
    for (const auto &[key, state] : next.declined) {
        assert(parseItemKey(key));
    }
    // The delete applied, the create left unanswered: the same.
    const RekordboxBaseline applied = nextBaseline(&in.previous, now, playlists, 200,
                                                   {"playlist:12", "member:12:" + Three, reused}, {reused}, {},
                                                   stickRelative, lowerKey);
    assert(!applied.findPlaylist(12));
    // Both applied: rekordbox's "Fresh".
    const RekordboxBaseline both = nextBaseline(&in.previous, now, playlists, 200,
                                                {"playlist:12", "member:12:" + Three, reused},
                                                {"playlist:12", "member:12:" + Three, reused}, {}, stickRelative,
                                                lowerKey);
    assert(both.findPlaylist(12)->path == "Fresh" && (both.findPlaylist(12)->members == Members{Three}));

    // Declines recorded for "Warmup" under 12 are another item's: an item
    // kept from the previous record does not carry them into the next
    // one, while the reused key says so. Other declines carry as ever.
    {
        RekordboxBaseline previous = in.previous;
        previous.declined = {{"playlist:12", "h-rename"}, {"member:12:" + Three, "h-add"}, {"order:12", "h-order"},
                             {"rating:" + Two, "h-old"}};
        const std::set<std::string> offered = {"playlist:12", "member:12:" + Three, "order:12", "rating:" + Two};
        const RekordboxBaseline carried =
            nextBaseline(&previous, now, playlists, 200, offered, {}, {}, stickRelative, lowerKey);
        assert(carried.declined.size() == 4 && "without the reused key: carried, as for any kept item");
        std::set<std::string> withReused = offered;
        withReused.insert(reused);
        const RekordboxBaseline next =
            nextBaseline(&previous, now, playlists, 200, withReused, {}, {}, stickRelative, lowerKey);
        if (next.declined.size() != 1) {
            for (const auto &[key, state] : next.declined) {
                std::cerr << "  carried: " << key << "\n";
            }
        }
        assert((next.declined == std::map<std::string, std::string>{{"rating:" + Two, "h-old"}}));
        // A record that already holds "Fresh" under 12 (a retry): its
        // declines are Fresh's own and carry.
        RekordboxBaseline retried = fresh();
        retried.declined = {{"member:12:" + Three, "h-fresh"}};
        const RekordboxBaseline again =
            nextBaseline(&retried, now, playlists, 200, withReused, {}, {}, stickRelative, lowerKey);
        assert(again.declined.count("member:12:" + Three) == 1);
    }
    std::cout << "a reused id's key: outside the grammar, the old playlist never kept, never declined (#99) OK\n";
}

// #559: who put a track, playlist or entry there, settled when a Sync
// writes the record. An item the record had keeps what it said, and in a
// record that did not say (a build before #559) nothing is known of it but
// a track's master ids. An item new to the record is rekordbox's only where
// this Sync brought rekordbox's to Engine: one both libraries already had
// may be Seabass's (a save held, a save in part, a 1.0.6 save in between).
void testSettleItemOrigins()
{
    using seabass::domain::keepPreviousItems;
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 settle: " << what << "\n";
        }
    };
    const auto unknownLines = [](const RekordboxBaseline &b, std::uint32_t id) {
        return b.declined.count("seabass-unknown:playlist:" + std::to_string(id));
    };
    NextInput in = nextInput();
    const auto ids = [](Track &t, std::uint32_t content, std::uint32_t db) {
        t.masterContentId = content;
        t.masterDbId = db;
        t.masterIdsRead = true;
    };
    ids(in.now[0], 0, 0);           // One: Seabass's ids
    ids(in.now[1], 4711, 900001);  // Two: rekordbox's
    // Three: new to the record, its ids unread.
    const std::set<std::string> brought = {"track:" + Three, "member:11:" + Three};

    // A record that knows: Seabass's entry of Two in Peak.
    {
        RekordboxBaseline previous = in.previous;
        previous.marksOwnAdditions = true;
        setItemOrigin(previous, "member:11:" + Two, ItemOrigin::Seabass);
        setItemOrigin(previous, "playlist:12", ItemOrigin::Seabass);
        RekordboxBaseline next =
            nextBaseline(&previous, in.now, in.playlists, 200, brought, brought, {}, stickRelative, lowerKey);
        settleItemOrigins(next, &previous, brought, {}, nullptr);
        expect(next.marksOwnAdditions, "a settled record knows");
        expect(itemOrigin(next, "member:11:" + Two) == ItemOrigin::Seabass, "a mark stays with its item");
        expect(itemOrigin(next, "member:11:" + One) == ItemOrigin::Rekordbox, "unmarked in a record that knows");
        // Review MUST 3: Seabass's ids (or mixed ones) win over the record's
        // "rekordbox": the row is Seabass's now.
        expect(itemOrigin(next, "track:" + One) == ItemOrigin::Seabass,
               "a track the record has as rekordbox's, with Seabass's ids now, is Seabass's");
        expect(itemOrigin(next, "track:" + Two) == ItemOrigin::Rekordbox, "rekordbox's ids keep rekordbox's");
        expect(!next.findPlaylist(12) && !next.declined.contains("seabass:playlist:12"),
               "a playlist gone takes its mark with it");
        // Condition 1: only rekordbox had it, and this Sync brought it.
        expect(itemOrigin(next, "member:11:" + Three) == ItemOrigin::Rekordbox,
               "an entry this Sync brought from rekordbox is rekordbox's");
        // Condition 1: both had it, the record did not.
        expect(itemOrigin(next, "playlist:13") == ItemOrigin::Unknown,
               "a playlist both had and the record did not: unknown");
        expect(itemOrigin(next, "member:13:" + Three) == ItemOrigin::Unknown,
               "an entry both had and the record did not: unknown");
        expect(unknownLines(next, 13) == 1, "one line for the playlist and its entry");
        expect(itemOrigin(next, "track:" + Three) == ItemOrigin::Unknown, "a new track with unread ids: unknown");

        // Kept back by a save that did not go through: the playlist this
        // Sync took out comes back with its mark; the one it took in goes,
        // and its line with it.
        keepPreviousItems(next, &previous, {"playlist:12", "playlist:13"});
        expect(next.findPlaylist(12) && itemOrigin(next, "playlist:12") == ItemOrigin::Seabass,
               "a playlist put back has its mark again");
        expect(!next.findPlaylist(13) && unknownLines(next, 13) == 0, "a playlist taken out has no origin left");
    }
    // Review SHOULD 6 and MUST 4: id 11 given to another playlist (#99, a
    // reused: key among what the Sync offered) is a new playlist, whatever
    // the record said of "Peak"; only its create brings its entries. A
    // rename (no reused: key) brings none of them.
    {
        RekordboxBaseline previous = in.previous;
        previous.marksOwnAdditions = true;
        const std::set<std::string> reused = {seabass::domain::reusedPlaylistItemKey(11, "Peak")};
        RekordboxBaseline next =
            nextBaseline(&previous, in.now, in.playlists, 200, reused, {}, {}, stickRelative, lowerKey);
        settleItemOrigins(next, &previous, {}, reused, nullptr);
        expect(itemOrigin(next, "playlist:11") == ItemOrigin::Unknown,
               "SHOULD 6: another playlist under a recorded id, not brought: unknown");
        expect(itemOrigin(next, "member:11:" + One) == ItemOrigin::Unknown,
               "SHOULD 6: its entries, not brought: unknown");
        std::set<std::string> created = reused;
        created.insert("playlist:11");
        RekordboxBaseline made =
            nextBaseline(&previous, in.now, in.playlists, 200, created, {"playlist:11"}, {}, stickRelative, lowerKey);
        settleItemOrigins(made, &previous, {"playlist:11"}, created, nullptr);
        expect(itemOrigin(made, "playlist:11") == ItemOrigin::Rekordbox
                   && itemOrigin(made, "member:11:" + Three) == ItemOrigin::Rekordbox,
               "a create under a reused id brings the playlist and its entries");
        // The same as a rename of Peak: Three is new to the record, and
        // the rename did not bring it.
        RekordboxBaseline renamed =
            nextBaseline(&previous, in.now, in.playlists, 200, {"playlist:11"}, {"playlist:11"}, {}, stickRelative, lowerKey);
        settleItemOrigins(renamed, &previous, {"playlist:11"}, {"playlist:11"}, nullptr);
        expect(itemOrigin(renamed, "member:11:" + Three) == ItemOrigin::Unknown,
               "MUST 4: a rename brings none of the playlist's entries");
        expect(itemOrigin(renamed, "member:11:" + One) == ItemOrigin::Rekordbox, "MUST 4: the recorded ones keep theirs");
    }
    // A record that does not know (written before #559).
    {
        const RekordboxBaseline previous = in.previous;
        RekordboxBaseline next =
            nextBaseline(&previous, in.now, in.playlists, 200, brought, brought, {}, stickRelative, lowerKey);
        settleItemOrigins(next, &previous, brought, {}, nullptr);
        expect(itemOrigin(next, "playlist:11") == ItemOrigin::Unknown
                   && itemOrigin(next, "member:11:" + One) == ItemOrigin::Unknown
                   && itemOrigin(next, "member:11:" + Two) == ItemOrigin::Unknown,
               "nothing an old record had is known to be rekordbox's");
        expect(itemOrigin(next, "member:11:" + Three) == ItemOrigin::Rekordbox,
               "what this Sync brought from rekordbox is rekordbox's");
        expect(unknownLines(next, 11) == 1, "the unknown entries of a playlist are one line");
        expect(itemOrigin(next, "track:" + One) == ItemOrigin::Seabass, "a track with Seabass's ids is Seabass's");
        expect(itemOrigin(next, "track:" + Two) == ItemOrigin::Rekordbox,
               "a track with rekordbox's ids is rekordbox's");
        // Put back from the old record into the new one: still unknown.
        keepPreviousItems(next, &previous, {"playlist:12"});
        expect(next.findPlaylist(12) && itemOrigin(next, "playlist:12") == ItemOrigin::Unknown,
               "put back from a record that did not know: unknown");
    }
    // The first record of an export (Remember this export): nothing in it
    // was brought, so nothing is known.
    {
        RekordboxBaseline first = nextBaseline(nullptr, in.now, in.playlists, 200, {}, {}, {}, stickRelative, lowerKey);
        settleItemOrigins(first, nullptr, {}, {}, nullptr);
        expect(itemOrigin(first, "playlist:11") == ItemOrigin::Unknown
                   && itemOrigin(first, "member:13:" + Three) == ItemOrigin::Unknown,
               "a first record knows no maker of a playlist or entry");
    }
    assert(failed == 0);
    std::cout << "settleItemOrigins (#559: kept, brought, unknown, carried back) OK\n";
}

void testRecordSeabassWrites()
{
    const NextInput in = nextInput();
    RekordboxBaseline b = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
    const auto unlisted = seabass::domain::recordSeabassWrites(
        b, {{One, std::vector<CuePoint>{CuePoint{CuePoint::Kind::Hot, 3, 3000.0, "", ""}}, 0},
            {Two, std::nullopt, 4},
            {Three, std::nullopt, std::nullopt, std::string("edited in Seabass")},
            {"contents/x/none.mp3", std::vector<CuePoint>{}, std::nullopt}},
        {});
    assert((unlisted == std::vector<std::string>{"contents/x/none.mp3"}));
    const auto &one = *b.findTrack(One);
    assert(one.cues.size() == 1 && one.cues[0].cue.hotCueNumber == 3 && one.cues[0].origin == ValueOrigin::Seabass);
    assert(!one.rating && one.ratingOrigin == ValueOrigin::Seabass && "0 stars is unrated, written by Seabass");
    const auto &two = *b.findTrack(Two);
    assert(two.rating == 4 && two.ratingOrigin == ValueOrigin::Seabass);
    assert(two.cues.empty() && "no cues written, none touched");
    assert(one.comment == "new" && "cues and a rating written, the comment untouched");
    const auto &three = *b.findTrack(Three);
    assert(three.comment == "edited in Seabass" && "a comment written is the recorded one (#108)");
    assert(three.ratingOrigin == ValueOrigin::Unknown && "a comment alone leaves the rating's origin");
    assert(b.declined.at("comment:" + Three) == seabass::domain::seabassCommentMarker("edited in Seabass")
           && "the record says Seabass wrote it");
    assert(!b.declined.count("comment:" + One) && !b.declined.count("comment:contents/x/none.mp3")
           && "no mark without a comment written, or for a track not listed");
    assert(seabass::domain::seabassCommentMarker("a") != seabass::domain::seabassCommentMarker("b"));
    assert(seabass::domain::seabassCommentMarker("a").rfind("written ", 0) == 0);
    RekordboxBaseline cleared = b;
    seabass::domain::recordSeabassWrites(cleared, {{Three, std::nullopt, std::nullopt, std::string()}}, {});
    assert(cleared.findTrack(Three)->comment.empty() && "a comment cleared is recorded cleared");
    assert(cleared.declined.at("comment:" + Three) == seabass::domain::seabassCommentMarker(""));
    std::cout << "recordSeabassWrites (cues and rating of Seabass origin, comments as written, unlisted reported) OK\n";
}

}  // namespace

void testKeepValueDeclined()
{
    // #440: a value kept from the previous record takes its declined entry
    // with it, so an answer remembered with a write that did not land (a
    // rating answered "keep Engine's", MetadataEdit::rememberAs) is not.
    const NextInput in = nextInput();
    assert(in.previous.declined.count("rating:" + Two) == 1);
    RekordboxBaseline next = baselineFrom(in.now, in.playlists, 200, stickRelative, lowerKey);
    next.declined["rating:" + One] = "kept 3 over rating:4";
    next.declined["rating:" + Two] = "kept 2 over rating:5";
    next.declined["comment:" + Three] = "h3";
    seabass::domain::keepPreviousItems(next, &in.previous, {"rating:" + One, "rating:" + Two});
    assert(next.declined.count("rating:" + One) == 0 && "none before: the answer goes");
    assert(next.declined.at("rating:" + Two) == in.previous.declined.at("rating:" + Two) && "previous's comes back");
    assert(next.declined.at("comment:" + Three) == "h3" && "another item's stays");
    seabass::domain::keepPreviousItems(next, nullptr, {"comment:" + Three});
    assert(next.declined.count("comment:" + Three) == 0);
    std::cout << "keepPreviousItems (a kept value takes its declined entry with it) OK\n";
}

// #474: a record made with two files under one key, read with a key each.
void testRekeyed()
{
    RekordboxBaseline record;
    record.tracks.resize(4);
    record.tracks[0].pathKey = record.tracks[1].pathKey = "twin";
    record.tracks[0].stickRelativePath = "Twin";
    record.tracks[1].stickRelativePath = "tWin";
    record.tracks[2].pathKey = "one";
    record.tracks[2].stickRelativePath = "One";
    record.tracks[3].pathKey = "no path";
    record.playlists.push_back({7, 0, false, "List", {"twin", "one", "no path"}});
    record.declined = {{"track:twin", "a"},          {"track:one", "b"},           {"member:7:one", "c"},
                       {"analysis:grid:one", "d"},   {"analysis:grid:twin", "e"},  {"order:7", "f"},
                       {"cue:hot:2:one", "g"},       {"rating:elsewhere", "h"}};
    assert(record.findTrack("twin") == &record.tracks[0]);  // the index is built

    const auto same = seabass::domain::rekeyed(record, lowerKey);
    assert(same.tracks[1].pathKey == "twin" && same.playlists[0].members == record.playlists[0].members
           && same.declined == record.declined && "nothing changes under the keys it has");

    const auto apart = seabass::domain::rekeyed(record, [](const std::string &path) { return "own " + path; });
    assert(apart.tracks[0].pathKey == "own Twin" && apart.tracks[1].pathKey == "own tWin");
    assert(apart.tracks[2].pathKey == "own One" && apart.tracks[3].pathKey == "no path");
    assert(apart.findTrack("own tWin") == &apart.tracks[1] && !apart.findTrack("twin"));
    assert((apart.playlists[0].members == Members{"own One", "no path"}) && "which of the two was in it is not known");
    assert((apart.declined
            == std::map<std::string, std::string>{{"track:own One", "b"},
                                                  {"track:own Twin", "not known a"},
                                                  {"track:own tWin", "not known a"},
                                                  {"member:7:own One", "c"},
                                                  {"member:7:own Twin", "not known"},
                                                  {"member:7:own tWin", "not known"},
                                                  {"analysis:grid:own One", "d"},
                                                  {"order:7", "f"},
                                                  {"cue:hot:2:own One", "g"},
                                                  {"rating:elsewhere", "h"}}));

    // A membership that was declined may have been declined for either.
    RekordboxBaseline answered = record;
    answered.playlists[0].members = {"one"};
    answered.declined = {{"member:7:twin", "a"}};
    const auto either = seabass::domain::rekeyed(answered, [](const std::string &path) { return "own " + path; });
    assert((either.declined
            == std::map<std::string, std::string>{{"member:7:own Twin", "not known"}, {"member:7:own tWin", "not known"}}));

    // So may a value. The mark of a comment Seabass wrote names its text and
    // holds for either; Engine's rating kept over rekordbox's asks anew.
    answered.declined = {{"comment:twin", "written ab"}, {"cue:hot:2:twin", "a"}, {"rating:twin", "kept 3 over b"}};
    const auto values = seabass::domain::rekeyed(answered, [](const std::string &path) { return "own " + path; });
    const std::map<std::string, std::string> each{{"comment:own Twin", "written ab"},
                                                  {"comment:own tWin", "written ab"},
                                                  {"cue:hot:2:own Twin", "not known a"},
                                                  {"cue:hot:2:own tWin", "not known a"}};
    assert(values.declined == each);

    // #559: who put a track, a playlist or an entry there goes with it to
    // the key of now, onto each of a key that is now two. A cue's mark goes
    // with one key, never onto two files.
    RekordboxBaseline origins = record;
    origins.declined = {{"seabass:track:twin", "added"},
                        {"seabass-unknown:track:one", "unknown"},
                        {"seabass:member:7:one", "added"},
                        {"seabass:playlist:7", "added"},
                        {"seabass-unknown:playlist:8", "entries\none\ntwin"},
                        {"seabass:cue:hot:2:one", "replaced 1000"},
                        {"seabass:cue:hot:3:twin", "replaced 2000"}};
    const auto originsApart =
        seabass::domain::rekeyed(origins, [](const std::string &path) { return "own " + path; });
    std::map<std::string, std::string> originsNow;
    for (const auto &[text, state] : originsApart.declined) {
        if (seabass::domain::isItemOriginKey(text)) {
            originsNow.emplace(text, state);
        }
    }
    const std::map<std::string, std::string> originsExpected{
        {"seabass:track:own Twin", "added"},
        {"seabass:track:own tWin", "added"},
        {"seabass-unknown:track:own One", "unknown"},
        {"seabass:member:7:own One", "added"},
        {"seabass:playlist:7", "added"},
        {"seabass-unknown:playlist:8", "entries\nown One\nown Twin\nown tWin"},
        {"seabass:cue:hot:2:own One", "replaced 1000"}};
    if (originsNow != originsExpected) {
        std::cerr << "FAIL #559b: rekeyed origins:";
        for (const auto &[text, state] : originsNow) {
            std::cerr << " [" << text << "=" << state << "]";
        }
        std::cerr << "\n";
    }
    assert(originsNow == originsExpected);

    // And back, once one of them is gone and the key is shared again.
    const auto back = seabass::domain::rekeyed(apart, lowerKey);
    assert(back.tracks[1].pathKey == "twin" && back.trackRowsOf("twin").size() == 2);
    assert((back.playlists[0].members == Members{"one", "no path"}) && back.declined.count("track:one") == 1);
    std::cout << "rekeyed (two files of one key apart, members and declines with them) OK\n";
}

// #570: what a Sync left open is marked, until it is answered, declined or
// the same in both libraries; the mark follows its track to another key.
void testLeftOpen()
{
    using namespace seabass::domain;
    RekordboxBaseline previous;
    for (const char *key : {"track:a", "track:b", "track:c", "order:7", "member:7:a"}) {
        markLeftOpen(previous, key);
    }
    RekordboxBaseline next;
    next.declined = {{"track:c", "no"}, {"open:track:gone", LeftOpenMark}};
    settleLeftOpen(next, &previous, {"track:new", "track:done"}, {"track:a", "track:done"}, {{"track:c", "no"}}, {"track:b"});
    assert((next.declined
            == std::map<std::string, std::string>{{"open:member:7:a", "asked"},
                                                  {"open:order:7", "asked"},
                                                  {"open:track:new", "asked"},
                                                  {"track:c", "no"}}));
    assert(isLeftOpen(next, "order:7") && !isLeftOpen(next, "track:a"));
    assert(leftOpenItem("open:track:x") == "track:x" && !leftOpenItem("track:x") && !isItemOriginKey("open:track:x"));

    RekordboxBaseline record;
    record.tracks.resize(3);
    record.tracks[0].pathKey = record.tracks[1].pathKey = "twin";
    record.tracks[0].stickRelativePath = "Twin";
    record.tracks[1].stickRelativePath = "tWin";
    record.tracks[2].pathKey = "one";
    record.tracks[2].stickRelativePath = "One";
    for (const char *key : {"member:7:one", "rating:twin", "order:7", "track:elsewhere"}) {
        markLeftOpen(record, key);
    }
    const auto apart = rekeyed(record, [](const std::string &path) { return "own " + path; });
    assert((apart.declined
            == std::map<std::string, std::string>{{"open:member:7:own One", "asked"},
                                                  {"open:order:7", "asked"},
                                                  {"open:rating:own Twin", "asked"},
                                                  {"open:rating:own tWin", "asked"},
                                                  {"open:track:elsewhere", "asked"}}));
    std::cout << "what a Sync left open is marked, and follows its track (#570) OK\n";
}

int main()
{
    testTracksCarriedWithUnknownOrigin();
    testPlaylistsTreeAndOrder();
    testParentByIdNotByPath();
    testLookups();
    testItemKeys();
    testNextBaseline();
    testDeletedPlaylistLeftOpen();
    testKeepMemberOrder();
    testKeepOrder();
    testKeepValueDeclined();
    testRecordSeabassWrites();
    testSettleItemOrigins();
    testReusedPlaylistKey();
    testRekeyed();
    testLeftOpen();
    std::cout << "rekordbox_baseline_test: all passed\n";
    return 0;
}
