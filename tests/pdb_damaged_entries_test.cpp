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
#include <vector>

#include "domain/catalog_damage.hpp"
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
        return t.filePath.size() >= fileName.size()
            && t.filePath.compare(t.filePath.size() - fileName.size(), fileName.size(), fileName) == 0;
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
    assert(said.rfind("The playlists in export.pdb could not be read, because an entry is damaged (", 0) == 0);
    assert(said.size() > 43 && said.substr(said.size() - 43) == "). Export your library from rekordbox again.");
    std::cout << "damaged playlist entry: a whole read stops, saying so OK\n";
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
    fs::remove_all(scratch);
    return 0;
}
