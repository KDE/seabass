// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A damaged track or playlist entry in export.pdb (#508), the rest of #506:
// one string of a row whose length is shorter than its own header, which
// the string reader refuses. The list used to stop at it. Now a damaged
// title or comment keeps the track, marked; a track whose file path does
// not read is left out and counted; damaged playlists leave every track in
// no playlist and say why. A read that does not ask for that stops with
// what was left out. Fixtures only, copied first.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <typeinfo>
#include <variant>
#include <vector>

#include "domain/catalog_damage.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/track_files.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::infrastructure::rekordbox::KaitaiRekordboxReader;
using seabass::infrastructure::rekordbox::PdbRowWriter;
using seabass::infrastructure::rekordbox::rekordboxPlaylistMemberships;
using seabass::infrastructure::rekordbox::rekordboxPlaylistTree;

namespace
{

constexpr std::size_t kFixtureTracks = 11;

fs::path copyFixture(const fs::path &fixture, const fs::path &stick)
{
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    fs::create_directories(pdb.parent_path());
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb", pdb);
    return pdb;
}

PdbRowWriter::NewTrack newTrack(const std::string &title)
{
    PdbRowWriter::NewTrack t;
    t.pathOnStick = "/Contents/A/B/" + title + ".mp3";
    t.title = title;
    t.artist = "Fine Artist";
    t.album = "Fine Album";
    t.key = "Fm";
    t.comment = "fine comment";
    t.date = "2026-12-27";
    return t;
}

// Makes the one short ASCII string `text` in export.pdb unreadable: its
// header says long ASCII, with a length shorter than that header.
void damageString(const fs::path &pdb, const std::string &text)
{
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    assert(text.size() < 63);
    const std::string named = std::string(1, static_cast<char>((text.size() + 1) * 2 + 1)) + text;
    const auto at = bytes.find(named);
    assert(at != std::string::npos && bytes.find(named, at + 1) == std::string::npos && "one row spells it");
    bytes[at] = '\x40';
    bytes[at + 1] = '\x01';
    bytes[at + 2] = '\0';
    std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
    out << bytes;
}

const domain::Track *byTitle(const std::vector<domain::Track> &tracks, const std::string &title)
{
    const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const auto &t) { return t.title == title; });
    return it == tracks.end() ? nullptr : &*it;
}

const domain::Track *byFile(const std::vector<domain::Track> &tracks, const std::string &fileName)
{
    const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const auto &t) {
        // With forward slashes, also on Windows.
        const std::string path = pathToGenericUtf8(pathFromUtf8(t.filePath));
        return path.size() >= fileName.size()
            && path.compare(path.size() - fileName.size(), fileName.size(), fileName) == 0;
    });
    return it == tracks.end() ? nullptr : &*it;
}

// The read that does not ask to tolerate damage: it stops with what was
// left out, in words that say what to do, never with the parser's own.
std::string strictReadRefusal(const fs::path &pioneer, domain::CatalogDamage *damage)
{
    KaitaiRekordboxReader reader(pathToUtf8(pioneer));
    try {
        (void)reader.readAll();
    } catch (const domain::CatalogDamaged &e) {
        *damage = e.damage();
        return e.what();
    } catch (const std::exception &e) {
        std::cerr << "stopped with " << typeid(e).name() << ": " << e.what() << "\n";
        assert(false && "a damaged entry stops a whole read with CatalogDamaged, saying what to do");
    }
    assert(false && "a read that is not told to tolerate damage does not go on as if nothing were missing");
    return {};
}

std::vector<domain::Track> tolerantRead(const fs::path &pioneer, domain::CatalogDamage *damage)
{
    KaitaiRekordboxReader reader(pathToUtf8(pioneer));
    reader.setTolerateDamagedEntries(true);
    std::vector<domain::Track> tracks;
    try {
        tracks = reader.readAll();
    } catch (const std::exception &e) {
        std::cerr << "stopped with: " << e.what() << "\n";
        assert(false && "one damaged entry does not stop the rekordbox list");
    }
    *damage = reader.damage();
    return tracks;
}

void trackEntriesCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "tracks";
    const fs::path pdb = copyFixture(fixture, stick);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        (void)writer.addTrack(newTrack("d-whole"));
        auto title = newTrack("d-title");
        title.title = "Zztitlebroken";
        (void)writer.addTrack(title);
        auto comment = newTrack("d-comment");
        comment.comment = "Zzcommentbroken";
        (void)writer.addTrack(comment);
        auto path = newTrack("d-path");
        path.pathOnStick = "/Contents/A/B/Zzpathbroken.mp3";
        (void)writer.addTrack(path);
        auto anlz = newTrack("d-anlz");
        anlz.analyzePath = "/PIONEER/USBANLZ/P0ZZ/0000ZZZZ/ANLZ0000.DAT";
        (void)writer.addTrack(anlz);
        assert(writer.commit());
    }
    damageString(pdb, "Zztitlebroken");
    damageString(pdb, "Zzcommentbroken");
    damageString(pdb, "/Contents/A/B/Zzpathbroken.mp3");
    damageString(pdb, "/PIONEER/USBANLZ/P0ZZ/0000ZZZZ/ANLZ0000.DAT");

    domain::CatalogDamage damage;
    const auto tracks = tolerantRead(stick / "PIONEER", &damage);
    assert(tracks.size() == kFixtureTracks + 4 && "only the track whose file path does not read is left out");
    assert(damage.tracksLeftOut == 1 && "and it is counted");
    assert(damage.playlistsUnread.empty());
    assert(byTitle(tracks, "d-path") == nullptr);

    const domain::Track *whole = byTitle(tracks, "d-whole");
    assert(whole && !whole->namesUnread && !whole->commentUnread && !whole->cuesDamaged);
    assert(whole->comment == "fine comment" && whole->artist == "Fine Artist");

    const domain::Track *title = byFile(tracks, "/d-title.mp3");
    assert(title && "a damaged title keeps the track in the list");
    assert(title->title.empty() && title->namesUnread && "marked as not readable");
    assert(!title->commentUnread && title->comment == "fine comment" && title->artist == "Fine Artist");

    const domain::Track *comment = byTitle(tracks, "d-comment");
    assert(comment && "a damaged comment keeps the track in the list");
    assert(comment->comment.empty() && comment->commentUnread && "an unread comment is not an empty one");
    assert(!comment->namesUnread && comment->artist == "Fine Artist");

    const domain::Track *anlz = byTitle(tracks, "d-anlz");
    assert(anlz && "a damaged analysis path keeps the track in the list");
    assert(anlz->cuesDamaged && anlz->cues.empty() && "its cues are unread, not none");

    for (const auto &t : tracks) {
        if (t.title.rfind("d-", 0) != 0 && !t.title.empty()) {
            assert(!t.namesUnread && !t.commentUnread && !t.cuesDamaged && "the fixture's own rows are whole");
        }
    }

    // A reader that did not read the catalog itself asks export.pdb for
    // the analysis paths: the damaged rows stop that no more than the list.
    {
        auto again = tracks;
        KaitaiRekordboxReader fresh(pathToUtf8(stick / "PIONEER"));
        fresh.setTolerateDamagedEntries(true);
        try {
            fresh.fillCues(again);
        } catch (const std::exception &e) {
            std::cerr << "stopped with: " << e.what() << "\n";
            assert(false && "the cue pass of a fresh reader reads past a damaged track entry");
        }
    }
    std::cout << "damaged track entries: kept and marked, or left out and counted OK\n";

    domain::CatalogDamage strict;
    const std::string said = strictReadRefusal(stick / "PIONEER", &strict);
    assert(strict.tracksLeftOut == 1);
    if (said != "1 track in export.pdb could not be read, because its entry is damaged. Export your library from "
                "rekordbox again.") {
        std::cerr << "said: " << said << "\n";
        assert(false && "the refusal says what happened, why and what to do");
    }
    std::cout << "damaged track entries: a whole read stops, saying so OK\n";
}

void playlistEntriesCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "playlists";
    const fs::path pdb = copyFixture(fixture, stick);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        const auto a = writer.addTrack(newTrack("p-a"));
        const auto list = writer.createPlaylist(0, "Zzlistbroken", false);
        (void)writer.appendPlaylistEntries(list, {a});
        assert(writer.commit());
    }
    {
        // Whole, the playlist reads.
        KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
        const auto tracks = reader.readTracks();
        const domain::Track *a = byTitle(tracks, "p-a");
        assert(a && a->playlists.size() == 1);
    }
    damageString(pdb, "Zzlistbroken");

    domain::CatalogDamage damage;
    const auto tracks = tolerantRead(stick / "PIONEER", &damage);
    assert(tracks.size() == kFixtureTracks + 1 && "damaged playlists stop no track");
    assert(damage.tracksLeftOut == 0);
    assert(!damage.playlistsUnread.empty() && "the playlists are said to be unread");
    for (const auto &t : tracks) {
        assert(t.playlists.empty() && "with the playlists unread, no track claims one");
    }
    std::cout << "damaged playlist entry: the tracks still read, the playlists said unread OK\n";

    domain::CatalogDamage strict;
    const std::string said = strictReadRefusal(stick / "PIONEER", &strict);
    assert(!strict.playlistsUnread.empty() && strict.tracksLeftOut == 0);
    // The parser's own words go to the log, not to the DJ.
    if (said != "The playlists in export.pdb could not be read, because an entry is damaged. Export your library "
                "from rekordbox again.") {
        std::cerr << "said: " << said << "\n";
        assert(false && "the refusal says what happened, why and what to do, in words for the DJ");
    }
    std::cout << "damaged playlist entry: a whole read stops, saying so OK\n";

    // The tree and the memberships read alone say the same, for every
    // caller (Create Engine Library, Sync), never in the parser's words.
    const auto refusalOf = [](const auto &read) {
        try {
            read();
        } catch (const domain::CatalogDamaged &e) {
            return std::string(e.what());
        } catch (const std::exception &e) {
            return std::string("not CatalogDamaged: ") + e.what();
        }
        return std::string("read");
    };
    const std::string playlistsText =
        "The playlists in export.pdb could not be read, because an entry is damaged. Export your library from "
        "rekordbox again.";
    const std::string pioneer = pathToUtf8(stick / "PIONEER");
    const std::string tree = refusalOf([&] { (void)rekordboxPlaylistTree(pioneer); });
    const std::string members = refusalOf([&] { (void)rekordboxPlaylistMemberships(pioneer); });
    if (tree != playlistsText || members != playlistsText) {
        std::cerr << "tree: " << tree << "\nmemberships: " << members << "\n";
        assert(false && "the playlists read alone say what happened, why and what to do");
    }
    std::cout << "damaged playlist entry: the tree and memberships read alone say so OK\n";
}

// The review of #508, N1: a file name that does not read set namesUnread,
// so Sync and Create Engine Library said the title, artist, album or key
// were missing. The name is the file path's last part, which did read.
void fileNameCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "filename";
    const fs::path pdb = copyFixture(fixture, stick);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        auto t = newTrack("f-name");
        t.pathOnStick = "/Contents/A/B/Zzfilenamebroken.mp3";
        (void)writer.addTrack(t);
        assert(writer.commit());
    }
    damageString(pdb, "Zzfilenamebroken.mp3");
    domain::CatalogDamage damage;
    const auto tracks = tolerantRead(stick / "PIONEER", &damage);
    assert(!damage.any());
    const domain::Track *t = byTitle(tracks, "f-name");
    assert(t);
    if (t->namesUnread || t->filename != "Zzfilenamebroken.mp3") {
        std::cerr << "namesUnread " << t->namesUnread << ", filename \"" << t->filename << "\"\n";
        assert(false && "a file name that does not read is the path's last part, and no name is unread");
    }
    std::cout << "damaged file name: taken from the file path OK\n";
}

// findTrackFiles(tempoAndKey) names the key a track's row points at: one
// damaged row elsewhere in the keys table cost it the key (#508).
void keyLookupCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "keys";
    const fs::path pdb = copyFixture(fixture, stick);
    std::uint32_t fine = 0;
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        auto broken = newTrack("k-broken");
        broken.key = "Zzkeybroken";
        (void)writer.addTrack(broken);
        auto whole = newTrack("k-fine");
        whole.key = "Fm";
        whole.analyzePath = "/PIONEER/USBANLZ/P0KK/0000KKKK/ANLZ0000.DAT";
        fine = writer.addTrack(whole);
        assert(writer.commit());
    }
    damageString(pdb, "Zzkeybroken");
    const auto files = infrastructure::rekordbox::findTrackFiles(pathToUtf8(stick / "PIONEER"), fine, true);
    assert(files && files->analysisFile == "/PIONEER/USBANLZ/P0KK/0000KKKK/ANLZ0000.DAT");
    assert(files->key && *files->key == "Fm" && "a damaged key row elsewhere costs this track nothing");
    std::cout << "damaged key row: another track's key is still found OK\n";
}


// The ticket's first test (#508): one track entry unreadable, with a record
// of the last sync. The track is not in the list, Engine still has it, and
// the record had it on both sides: read as "removed in rekordbox", Sync
// would offer to remove it from Engine, already ticked. Nothing may be
// removed while a track is left out, since any of Engine's may be it.
void syncOffersNoRemovalCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "sync";
    const fs::path pdb = copyFixture(fixture, stick);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        (void)writer.addTrack(newTrack("s-kept"));
        auto lost = newTrack("s-lost");
        lost.pathOnStick = "/Contents/A/B/Zzsyncpathbroken.mp3";
        (void)writer.addTrack(lost);
        assert(writer.commit());
    }
    std::vector<domain::Track> recorded;
    {
        KaitaiRekordboxReader whole(pathToUtf8(stick / "PIONEER"));
        recorded = whole.readTracks();
    }
    assert(recorded.size() == kFixtureTracks + 2);
    std::vector<domain::Track> engine;
    for (const auto &t : recorded) {
        domain::Track e = t;
        e.format = "engine";
        e.sourceId = "e" + t.sourceId;
        engine.push_back(std::move(e));
    }
    {
        // Engine's own track, which no record has: kept as it always was,
        // said as it always was.
        domain::Track own = engine.front();
        own.sourceId = "e-own";
        own.title = "s-engine-own";
        own.filePath = pathToGenericUtf8(stick / "Contents" / "own.mp3");
        engine.push_back(std::move(own));
    }
    const domain::Track *lostRow = byTitle(recorded, "s-lost");
    assert(lostRow);
    const std::string lostPath = lostRow->filePath;

    damageString(pdb, "/Contents/A/B/Zzsyncpathbroken.mp3");
    domain::CatalogDamage damage;
    const auto now = tolerantRead(stick / "PIONEER", &damage);
    assert(damage.tracksLeftOut == 1 && byTitle(now, "s-lost") == nullptr);

    domain::EngineUpdateInput in;
    in.rekordbox = now;
    in.engine = engine;
    in.stickRelativeOf = [](const std::string &path) { return path; };
    in.pathKeyOf = [](const std::string &path) { return path; };
    in.baseline = domain::baselineFrom(recorded, {}, 1, in.stickRelativeOf, in.pathKeyOf);
    in.baseline->marksOwnAdditions = true;  // nothing marked Seabass's (#559): all of it rekordbox's
    in.rekordboxTracksLeftOut = damage.tracksLeftOut;
    const auto proposal = domain::EngineUpdatePlanner::plan(in);
    for (const auto &remove : proposal.tracksToRemove) {
        std::cerr << "offered: remove " << remove.pathKey << " (" << remove.header.reasonText << ")\n";
    }
    assert(proposal.tracksToRemove.empty() && "no removal is offered while a track entry is left out");
    for (const auto &c : proposal.conflicts) {
        for (const auto *choices : {&c.rekordboxChoice, &c.engineChoice}) {
            for (const auto &edit : *choices) {
                assert(!std::holds_alternative<domain::TrackToRemove>(edit) && "nor asked about");
            }
        }
    }
    const auto kept = std::find_if(proposal.engineOwnKept.begin(), proposal.engineOwnKept.end(),
                                   [&](const auto &k) { return k.engine.filePath == lostPath; });
    assert(kept != proposal.engineOwnKept.end() && "Engine's track is kept, and the row says why");
    if (kept->header.reasonText
        != "rekordbox does not list this track now, but 1 track in export.pdb could not be read, and this may be "
           "it. Seabass removes no track while one is missing. Export your library from rekordbox again.") {
        std::cerr << "said: " << kept->header.reasonText << "\n";
        assert(false && "the kept row says what happened, why and what to do");
    }

    const auto own = std::find_if(proposal.engineOwnKept.begin(), proposal.engineOwnKept.end(),
                                  [&](const auto &k) { return k.engine.title == "s-engine-own"; });
    assert(own != proposal.engineOwnKept.end());
    if (own->header.reasonText != "Engine DJ added this track after Seabass last recorded the stick") {
        std::cerr << "said: " << own->header.reasonText << "\n";
        assert(false && "Engine's own track is said as before: no record ever had it in rekordbox");
    }

    // More are missing than anybody can count (#568): the same, without a
    // number.
    for (const std::size_t counted : {0, 1}) {
        in.rekordboxTracksLeftOut = counted;
        in.rekordboxTracksUncounted = true;
        const auto uncounted = domain::EngineUpdatePlanner::plan(in);
        assert(uncounted.tracksToRemove.empty() && "no removal is offered while tracks are missing");
        const auto row = std::find_if(uncounted.engineOwnKept.begin(), uncounted.engineOwnKept.end(),
                                      [&](const auto &k) { return k.engine.filePath == lostPath; });
        assert(row != uncounted.engineOwnKept.end());
        if (row->header.reasonText
            != "rekordbox does not list this track now, but some tracks in export.pdb could not be read, and this "
               "may be one of them. Seabass removes no track while one is missing. Export your library from "
               "rekordbox again.") {
            std::cerr << "said: " << row->header.reasonText << "\n";
            assert(false && "the kept row says so without a number");
        }
    }
    in.rekordboxTracksUncounted = false;

    // The same read whole: the removal is what a whole list asks.
    in.rekordboxTracksLeftOut = 0;
    const auto whole = domain::EngineUpdatePlanner::plan(in);
    assert(whole.tracksToRemove.size() == 1 && whole.tracksToRemove.front().engine.filePath == lostPath
           && "the test would see a removal");
    std::cout << "sync with a track entry left out: no removal offered OK\n";
}

// A comment export.pdb could not read (#508) is no empty comment: Sync
// neither clears Engine's on the strength of it nor asks, whatever Engine
// did with its own since the record.
void syncLeavesUnreadCommentCase()
{
    for (const std::string engineComment : {"fine comment", "Engine's own comment"}) {
        domain::Track recorded;
        recorded.format = "rekordbox";
        recorded.sourceId = "1";
        recorded.title = "c-track";
        recorded.filePath = "/stick/Contents/c-track.mp3";
        recorded.comment = "fine comment";
        domain::Track now = recorded;
        now.comment.clear();
        now.commentUnread = true;
        domain::Track engine = recorded;
        engine.format = "engine";
        engine.sourceId = "e1";
        engine.comment = engineComment;

        domain::EngineUpdateInput in;
        in.rekordbox = {now};
        in.engine = {engine};
        in.stickRelativeOf = [](const std::string &path) { return path; };
        in.pathKeyOf = [](const std::string &path) { return path; };
        in.baseline = domain::baselineFrom({recorded}, {}, 1, in.stickRelativeOf, in.pathKeyOf);
        const auto proposal = domain::EngineUpdatePlanner::plan(in);
        const std::string key = domain::commentItemKey(recorded.filePath);
        for (const auto &m : proposal.metadataToEngine) {
            assert(m.field != domain::MetadataEdit::Field::Comment && "no comment written over Engine's");
        }
        for (const auto &m : proposal.restoresToRekordbox) {
            assert(m.field != domain::MetadataEdit::Field::Comment && "nor over rekordbox's");
        }
        for (const auto &c : proposal.conflicts) {
            if (c.header.key == key) {
                std::cerr << "asked: " << c.header.reasonText << "\n";
            }
            assert(c.header.key != key && "nothing asked on an unread comment");
        }
    }
    std::cout << "sync with an unread comment: nothing planned on it OK\n";
}


// The issue's comment: a damaged artwork row left the track without a
// cover, unmarked, so Create Engine Library and new tracks in Sync went
// without one, ticked and not counted. A track that names an artwork row
// that does not read is marked; a whole read does not stop for it, and a
// track whose cover reads is not marked.
void artworkEntryCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "artwork";
    const fs::path pdb = copyFixture(fixture, stick);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        auto broken = newTrack("d-art");
        broken.artworkPath = "/PIONEER/Artwork/00001/zzartbroken.jpg";
        (void)writer.addTrack(broken);
        auto whole = newTrack("d-artwhole");
        whole.artworkPath = "/PIONEER/Artwork/00001/zzartwhole.jpg";
        (void)writer.addTrack(whole);
        assert(writer.commit());
    }
    damageString(pdb, "/PIONEER/Artwork/00001/zzartbroken.jpg");

    std::vector<domain::Track> tracks;
    {
        KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
        try {
            tracks = reader.readAll();
        } catch (const std::exception &e) {
            std::cerr << "stopped with: " << e.what() << "\n";
            assert(false && "a damaged artwork row stops no read: the track says it");
        }
        assert(!reader.damage().any() && "no track entry was left out");
    }
    assert(tracks.size() == kFixtureTracks + 2);
    const domain::Track *broken = byTitle(tracks, "d-art");
    assert(broken && broken->artworkPath.empty());
    assert(broken->artworkUnread && "a cover that does not read is marked, not taken for none");
    assert(!broken->namesUnread && broken->artist == "Fine Artist");
    const domain::Track *whole = byTitle(tracks, "d-artwhole");
    assert(whole && !whole->artworkPath.empty() && !whole->artworkUnread);
    for (const auto &t : tracks) {
        if (t.title != "d-art") {
            assert(!t.artworkUnread && "the other rows' covers read");
        }
    }
    std::cout << "damaged artwork entry: the track is marked OK\n";
}


// The review of #508, M1: a save while a track entry is left out recorded
// the short list, so the record forgot the track, its places and its
// declines, and a comment that did not read was recorded as none. At the
// next Sync with the whole list a track deleted in Engine came back
// ticked, so did its places, and a comment cleared in Engine came back.
// While tracks are left out, the record keeps what it knew of every track
// not in the list; an unread comment keeps the comment recorded, and a
// track the record did not have is not recorded with "no comment".
void recordKeepsLeftOutCase()
{
    const auto stickRelative = [](const std::string &path) {
        return path.rfind("/stick/", 0) == 0 ? path.substr(7) : std::string();
    };
    const auto keyOf = [](const std::string &path) { return path; };
    const auto rb = [](const std::string &id, const std::string &relative,
                       std::vector<domain::PlaylistMembership> playlists, const std::string &comment) {
        domain::Track t;
        t.format = "rekordbox";
        t.sourceId = id;
        t.filePath = "/stick/" + relative;
        t.filename = relative.substr(relative.rfind('/') + 1);
        t.title = relative;
        t.artist = "Artist";
        t.durationSeconds = 200.0;
        t.fileSizeBytes = 1000;
        t.playlists = std::move(playlists);
        t.comment = comment;
        return t;
    };
    std::vector<domain::PlaylistInfo> playlists(2);
    playlists[0].path = playlists[0].name = "P";
    playlists[0].id = 1;
    playlists[0].titles = {"P"};
    playlists[1].path = playlists[1].name = "Q";
    playlists[1].id = 2;
    playlists[1].titles = {"Q"};
    const domain::Track a = rb("1", "Music/A.mp3", {{"P", 0, 1}, {"Q", 0, 2}}, "ac");
    const domain::Track b = rb("2", "Music/B.mp3", {{"P", 1, 1}}, "");
    const domain::Track c = rb("3", "Music/C.mp3", {}, "cc");
    const domain::Track d = rb("4", "Music/D.mp3", {}, "dc");
    const std::string keyA = "Music/A.mp3";
    const std::string keyC = "Music/C.mp3";
    const std::string keyD = "Music/D.mp3";
    domain::RekordboxBaseline record = domain::baselineFrom({a, b, c}, playlists, 14204, stickRelative, keyOf);
    // An earlier Sync left A's place in Q out.
    record.declined.emplace(domain::memberItemKey(2, keyA), "declined-state");

    // This export: A's entry is damaged and left out, C's and D's comments
    // do not read; D is new.
    domain::Track cUnread = c;
    cUnread.comment.clear();
    cUnread.commentUnread = true;
    domain::Track dUnread = d;
    dUnread.comment.clear();
    dUnread.commentUnread = true;
    domain::Track bShort = b;
    bShort.playlists = {{"P", 0, 1}};
    const domain::RekordboxBaseline next = domain::nextBaseline(&record, {bShort, cUnread, dUnread}, playlists, 15000,
                                                                {}, {}, {}, stickRelative, keyOf, nullptr, 1);
    assert(next.findTrack(keyA) && "the record keeps the track left out");
    const auto *p = next.findPlaylist(1);
    const auto *q = next.findPlaylist(2);
    assert(p && q);
    assert(p->members == (std::vector<std::string>{keyA, "Music/B.mp3"}) && "and its place, where it was");
    assert(q->members == std::vector<std::string>{keyA});
    assert(next.declined.count(domain::memberItemKey(2, keyA)) && "and what was left out of a Sync about it");
    assert(next.findTrack(keyA)->comment == "ac");
    assert(next.findTrack(keyC) && next.findTrack(keyC)->comment == "cc" && "an unread comment keeps the record's");
    assert(!next.findTrack(keyD) && "a track never recorded is not recorded with no comment");

    // The same with every entry read: the record is the list.
    const domain::RekordboxBaseline whole =
        domain::nextBaseline(&record, {bShort, c}, playlists, 15000, {}, {}, {}, stickRelative, keyOf);
    assert(!whole.findTrack(keyA) && "a whole list records what it lists");

    // The next Sync, with the whole list again. Since the last one the DJ
    // deleted A in Engine and cleared C's comment there.
    domain::Track bEngine = b;
    bEngine.format = "engine";
    bEngine.sourceId = "e2";
    bEngine.playlists = {{"P", 0}};
    domain::Track cEngine = c;
    cEngine.format = "engine";
    cEngine.sourceId = "e3";
    cEngine.comment.clear();
    domain::EngineUpdateInput in;
    in.rekordbox = {a, b, c};
    in.engine = {bEngine, cEngine};
    in.rekordboxPlaylists = playlists;
    in.enginePlaylists = {{"P", false, 1, {"P"}}, {"Q", false, 1, {"Q"}}};
    in.baseline = next;
    in.currentSequence = 15132;
    in.stickRelativeOf = stickRelative;
    in.pathKeyOf = keyOf;
    in.fileExists = [](const std::string &) { return true; };
    const auto proposal = domain::EngineUpdatePlanner::plan(in);
    for (const auto &add : proposal.tracksToAdd) {
        if (add.pathKey == keyA && add.header.checkedByDefault) {
            std::cerr << "ticked: " << add.header.reasonText << "\n";
            assert(false && "a track deleted in Engine does not come back ticked");
        }
    }
    for (const auto &m : proposal.membership) {
        if (m.pathKey == keyA && m.header.checkedByDefault) {
            std::cerr << "ticked: " << m.playlistPath << ": " << m.header.reasonText << "\n";
            assert(false && "nor its places");
        }
    }
    for (const auto &m : proposal.metadataToEngine) {
        if (m.pathKey == keyC && m.field == domain::MetadataEdit::Field::Comment && m.header.checkedByDefault) {
            std::cerr << "ticked: " << m.header.reasonText << "\n";
            assert(false && "a comment cleared in Engine does not come back ticked");
        }
    }
    std::cout << "a save with a track left out: the record keeps what it knew OK\n";

    // A new track the DJ unticked in an earlier Sync: the record has only
    // its "no", no row. Its entry is then left out, and a Sync is saved.
    const domain::Track e = rb("5", "Music/E.mp3", {{"P", 2, 1}}, "ec");
    const std::string keyE = "Music/E.mp3";
    domain::EngineUpdateInput first;
    first.rekordbox = {b, c, e};
    first.engine = {bEngine, cEngine};
    first.rekordboxPlaylists = playlists;
    first.enginePlaylists = {{"P", false, 1, {"P"}}, {"Q", false, 1, {"Q"}}};
    domain::RekordboxBaseline withNo = domain::baselineFrom({b, c}, playlists, 14204, stickRelative, keyOf);
    first.baseline = withNo;
    first.currentSequence = 14300;
    first.stickRelativeOf = stickRelative;
    first.pathKeyOf = keyOf;
    first.fileExists = [](const std::string &) { return true; };
    std::size_t noes = 0;
    for (const auto &add : domain::EngineUpdatePlanner::plan(first).tracksToAdd) {
        if (add.pathKey == keyE) {
            withNo.declined.emplace(add.header.key, add.header.rekordboxState);
            ++noes;
        }
    }
    assert(noes == 1 && "E is offered as new at first");
    for (const auto &m : domain::EngineUpdatePlanner::plan(first).membership) {
        if (m.pathKey == keyE) {
            withNo.declined.emplace(m.header.key, m.header.rekordboxState);
        }
    }
    const domain::RekordboxBaseline afterShort = domain::nextBaseline(&withNo, {b, c}, playlists, 15000, {}, {}, {},
                                                                      stickRelative, keyOf, nullptr, 1);
    for (const auto &[key, hash] : withNo.declined) {
        if (!afterShort.declined.count(key)) {
            std::cerr << "dropped: " << key << "\n";
        }
        assert(afterShort.declined.count(key) && "the no to a track left out is kept");
    }
    first.baseline = afterShort;
    first.currentSequence = 15132;
    for (const auto &add : domain::EngineUpdatePlanner::plan(first).tracksToAdd) {
        if (add.pathKey == keyE && add.header.checkedByDefault) {
            std::cerr << "ticked: " << add.header.reasonText << "\n";
            assert(false && "a track the DJ said no to does not come back ticked");
        }
    }
    std::cout << "a save with a declined track left out keeps the no OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: pdb_damaged_entries_test <tests/fixtures/testshark_t73>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "seabass_pdb_damaged_entries_test";
    fs::remove_all(scratch);
    trackEntriesCase(fixture, scratch);
    playlistEntriesCase(fixture, scratch);
    keyLookupCase(fixture, scratch);
    syncOffersNoRemovalCase(fixture, scratch);
    syncLeavesUnreadCommentCase();
    artworkEntryCase(fixture, scratch);
    recordKeepsLeftOutCase();
    fileNameCase(fixture, scratch);
    fs::remove_all(scratch);
    return 0;
}
