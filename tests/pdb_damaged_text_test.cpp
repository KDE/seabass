// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A text of export.pdb whose length runs past its page (#566). Reading one
// left the page's stream failed, and every row behind it on that page was
// lost with it, or the whole library where the page went on past sixteen
// rows. Now it costs what #508 decided a damaged text costs: that value, or
// that one row. And a page that is not its table's own (#568). Fixtures
// only, copied first.
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/ports/progress_reporter.hpp"
#include "domain/catalog_damage.hpp"
#include "domain/track.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cleanup_writer.hpp"
#include "infrastructure/rekordbox/track_files.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using infrastructure::rekordbox::KaitaiRekordboxReader;
using infrastructure::rekordbox::PdbRowWriter;

namespace
{

constexpr std::size_t kFixtureTracks = 11;
// Enough for the tracks to fill pages of their own, and for every lookup
// table to have more than sixteen rows on a page.
constexpr int kAdded = 40;
constexpr std::size_t kPageSize = 4096;

std::string number(int i)
{
    return (i < 10 ? "0" : "") + std::to_string(i);
}

// Every text of added track `i` names it, so each is in the file once.
PdbRowWriter::NewTrack added(int i)
{
    const std::string n = number(i);
    PdbRowWriter::NewTrack t;
    t.pathOnStick = "/Contents/Zzpath" + n + "/Zzfile" + n + ".mp3";
    t.title = "Zztitle" + n;
    t.artist = "Zzartist" + n;
    t.album = "Zzalbum" + n;
    t.genre = "Zzgenre" + n;
    t.key = "Zzkey" + n;
    t.comment = "Zzcomment" + n;
    t.analyzePath = "/PIONEER/USBANLZ/P0ZZ/000000" + n + "/ANLZ0000.DAT";
    t.artworkPath = "/PIONEER/Artwork/00001/zz" + n + ".jpg";
    t.date = "2026-12-28";
    return t;
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

// A stick with the fixture's tracks, the added ones, and one playlist
// holding the last of those.
fs::path makeStick(const fs::path &fixture, const fs::path &stick)
{
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    write(pdb, bytesOf(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb"));
    PdbRowWriter writer(pathToUtf8(pdb));
    std::uint32_t last = 0;
    for (int i = 0; i < kAdded; ++i) {
        auto t = added(i);
        if (i == 20) {
            t.title = "Zz\xc3\xbc" "ber";  // not ASCII: stored as UTF-16
        }
        last = writer.addTrack(t);
    }
    const auto list = writer.createPlaylist(0, "Zzlist", false);
    (void)writer.appendPlaylistEntries(list, {last});
    assert(writer.commit());
    return pdb;
}

// Where the one short ASCII string `text` starts, its header included.
std::size_t placeOf(const std::string &bytes, const std::string &text)
{
    assert(text.size() < 63);
    const std::string stored = std::string(1, static_cast<char>((text.size() + 1) * 2 + 1)) + text;
    const auto at = bytes.find(stored);
    assert(at != std::string::npos && bytes.find(stored, at + 1) == std::string::npos && "one row spells it");
    return at;
}

constexpr char LongAscii = '\x40';
constexpr char LongUtf16 = '\x90';

// The text at `at` says it is a long one, of 65535 bytes.
void overrunAt(std::string &bytes, std::size_t at, char kind)
{
    bytes[at] = kind;
    bytes[at + 1] = '\xff';
    bytes[at + 2] = '\xff';
}

std::string overrun(std::string bytes, const std::string &text, char kind = LongAscii)
{
    overrunAt(bytes, placeOf(bytes, text), kind);
    return bytes;
}

std::uint32_t u32At(const std::string &bytes, std::size_t at)
{
    std::uint32_t value = 0;
    for (std::size_t i = 4; i-- > 0;) {
        value = value << 8 | static_cast<unsigned char>(bytes[at + i]);
    }
    return value;
}

// The file with the page a text is on saying it is of another table: one
// byte of its type field.
std::string ofAnotherTable(std::string bytes, std::size_t inPage)
{
    bytes[inPage / kPageSize * kPageSize + 8] = '\x63';
    return bytes;
}

struct Read
{
    std::vector<domain::Track> tracks;
    domain::CatalogDamage damage;

    const domain::Track *added(int i) const
    {
        const std::string file = "Zzfile" + number(i) + ".mp3";
        const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const auto &t) {
            return t.filePath.size() > file.size()
                && t.filePath.compare(t.filePath.size() - file.size(), file.size(), file) == 0;
        });
        return it == tracks.end() ? nullptr : &*it;
    }
};

Read readWith(const fs::path &pdb, const std::string &bytes)
{
    write(pdb, bytes);
    KaitaiRekordboxReader reader(pathToUtf8(pdb.parent_path().parent_path()));
    reader.setTolerateDamagedEntries(true);
    Read read;
    try {
        read.tracks = reader.readTracks();
    } catch (const std::exception &e) {
        std::cerr << "stopped with: " << e.what() << "\n";
        assert(false && "one damaged text does not stop the rekordbox list");
    }
    read.damage = reader.damage();
    return read;
}

// Every track the damage is not in reads as it did before.
void othersAreWhole(const Read &read, const Read &whole, const std::string &what, int damagedTrack)
{
    for (const domain::Track &was : whole.tracks) {
        const domain::Track *own = whole.added(damagedTrack);
        if (own && own->sourceId == was.sourceId) {
            continue;
        }
        const auto now = std::find_if(read.tracks.begin(), read.tracks.end(),
                                      [&](const auto &t) { return t.sourceId == was.sourceId; });
        const bool same = now != read.tracks.end() && now->filePath == was.filePath && now->filename == was.filename
            && now->title == was.title && now->artist == was.artist && now->album == was.album
            && now->genre == was.genre && now->key == was.key && now->comment == was.comment
            && now->artworkPath == was.artworkPath && now->analysisFile == was.analysisFile && !now->namesUnread
            && !now->genreUnread && !now->commentUnread && !now->artworkUnread && !now->cuesDamaged;
        if (!same) {
            std::cerr << what << ": track " << was.sourceId << " \"" << was.title << "\" "
                      << (now == read.tracks.end() ? "is missing" : "lost a value") << "\n";
            assert(false && "a damaged text costs no other track anything");
        }
    }
}

// Each added track's title in turn: the ticket's case, wherever on its page
// the row is.
void titleCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    bool firstOnPage = false;
    for (int i = 0; i < kAdded; ++i) {
        if (i == 20) {
            continue;
        }
        const std::string text = "Zztitle" + number(i);
        if (i > 0 && i != 21) {
            // The rows of a page lie in the order they were added.
            firstOnPage = firstOnPage
                || placeOf(bytes, text) / kPageSize != placeOf(bytes, "Zztitle" + number(i - 1)) / kPageSize;
        }
        for (const char kind : {LongAscii, LongUtf16}) {
            const Read read = readWith(pdb, overrun(bytes, text, kind));
            assert(!read.damage.any() && read.tracks.size() == whole.tracks.size());
            othersAreWhole(read, whole, text, i);
            const domain::Track *t = read.added(i);
            assert(t && t->title.empty() && t->namesUnread && "the title alone is unread");
            assert(t->comment == "Zzcomment" + number(i) && !t->commentUnread && t->artist == "Zzartist" + number(i));
            assert(t->filename == "Zzfile" + number(i) + ".mp3" && !t->analysisFile.empty() && !t->cuesDamaged);
        }
    }
    assert(firstOnPage && "one of the rows is the first of its page");

    // A title that is UTF-16 as rekordbox writes it.
    std::string damaged = bytes;
    const std::string stored("Z\0z\0\xfc\0b\0e\0r\0", 12);
    const auto at = damaged.find(stored);
    assert(at != std::string::npos && at > 4 && damaged[at - 4] == LongUtf16);
    overrunAt(damaged, at - 4, LongUtf16);
    assert(whole.added(20) && whole.added(20)->title == "Zz\xc3\xbc" "ber");
    const Read read = readWith(pdb, damaged);
    assert(!read.damage.any());
    othersAreWhole(read, whole, "the UTF-16 title", 20);
    assert(read.added(20) && read.added(20)->title.empty() && read.added(20)->namesUnread);
    std::cout << "a title running past its page, on every row OK\n";
}

void otherTrackTextsCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    const Read comment = readWith(pdb, overrun(bytes, "Zzcomment03"));
    assert(!comment.damage.any());
    othersAreWhole(comment, whole, "comment", 3);
    assert(comment.added(3) && comment.added(3)->commentUnread && !comment.added(3)->analysisFile.empty());

    const Read name = readWith(pdb, overrun(bytes, "Zzfile03.mp3"));
    assert(!name.damage.any());
    othersAreWhole(name, whole, "file name", 3);
    assert(name.added(3) && name.added(3)->filename == "Zzfile03.mp3" && !name.added(3)->namesUnread);

    const Read anlz = readWith(pdb, overrun(bytes, added(3).analyzePath));
    assert(!anlz.damage.any());
    othersAreWhole(anlz, whole, "analysis path", 3);
    assert(anlz.added(3) && anlz.added(3)->cuesDamaged && anlz.added(3)->analysisFile.empty());

    // The cues are read by a reader of its own, which asks export.pdb for
    // the analysis paths again. No analysis file is on this stick: a track
    // whose path was found says its file is missing, one whose path was lost
    // says nothing, and would pass for a track without cues.
    {
        auto tracks = anlz.tracks;
        KaitaiRekordboxReader fresh(pathToUtf8(pdb.parent_path().parent_path()));
        fresh.fillCues(tracks);
        for (const domain::Track &t : tracks) {
            if (t.title == "Zztitle03") {
                assert(t.cuesDamaged && !t.cueFileMissing);
            } else if (t.title.rfind("Zz", 0) == 0) {
                assert(t.cueFileMissing && "the tracks behind it keep their analysis files");
            }
        }
    }

    // Nothing says which file the row is: left out, counted, once.
    const Read path = readWith(pdb, overrun(bytes, added(3).pathOnStick));
    assert(path.damage.tracksLeftOut == 1 && path.damage.playlistsUnread.empty());
    assert(path.tracks.size() == whole.tracks.size() - 1 && !path.added(3));
    othersAreWhole(path, whole, "file path", 3);
    try {
        (void)KaitaiRekordboxReader(pathToUtf8(pdb.parent_path().parent_path())).readTracks();
        assert(false && "a whole read stops when a track was left out");
    } catch (const domain::CatalogDamaged &e) {
        assert(e.damage().tracksLeftOut == 1);
    }
    std::cout << "the other texts of a track OK\n";
}

void lookupTablesCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    using Track = domain::Track;
    const struct
    {
        const char *what;
        std::string text;
        std::function<bool(const Track &)> unread;
    } tables[] = {
        {"artist", "Zzartist03", [](const Track &t) { return t.artist.empty() && t.namesUnread; }},
        {"album", "Zzalbum03", [](const Track &t) { return t.album.empty() && t.namesUnread; }},
        {"genre", "Zzgenre03", [](const Track &t) { return t.genre.empty() && t.genreUnread; }},
        {"key", "Zzkey03", [](const Track &t) { return t.key.empty() && t.keyUnread; }},
        {"artwork", added(3).artworkPath, [](const Track &t) { return t.artworkPath.empty() && t.artworkUnread; }},
    };
    for (const auto &table : tables) {
        for (const char kind : {LongAscii, LongUtf16}) {
            const Read read = readWith(pdb, overrun(bytes, table.text, kind));
            assert(!read.damage.any() && read.tracks.size() == whole.tracks.size());
            othersAreWhole(read, whole, table.what, 3);
            assert(read.added(3) && table.unread(*read.added(3)) && "the one track that names the row says so");
            assert(read.added(3)->title == "Zztitle03");
        }
    }

    // The key of one track, looked up on its own.
    write(pdb, overrun(bytes, "Zzkey03"));
    const auto id = static_cast<std::uint32_t>(std::stoul(whole.added(kAdded - 1)->sourceId));
    const auto files =
        infrastructure::rekordbox::findTrackFiles(pathToUtf8(pdb.parent_path().parent_path()), id, true);
    assert(files && files->key == "Zzkey" + number(kAdded - 1));
    std::cout << "artist, album, genre, key and artwork rows OK\n";
}

// Damaged playlists are unread, all of them, and cost no track (#508).
void playlistCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    assert(whole.added(kAdded - 1)->playlists.size() == 1);
    const Read read = readWith(pdb, overrun(bytes, "Zzlist"));
    assert(!read.damage.playlistsUnread.empty() && read.damage.tracksLeftOut == 0);
    othersAreWhole(read, whole, "playlist", -1);
    for (const domain::Track &t : read.tracks) {
        assert(t.playlists.empty());
    }
    std::cout << "a playlist OK\n";
}

// Free Up Space lists the analysis files no library names, for deletion. A
// title that does not read hides no track from it: before, the scan refused,
// since the tracks behind that row were left out. A file path that does not
// read still refuses.
void unusedFilesCase(const fs::path &pdb, const std::string &bytes)
{
    const fs::path stick = pdb.parent_path().parent_path().parent_path();
    const auto file = [&](const std::string &fromRoot) { return stick / pathFromUtf8(fromRoot.substr(1)); };
    for (int i = 0; i < kAdded; ++i) {
        write(file(added(i).analyzePath), "x");
        write(file(added(i).artworkPath), "x");
    }
    const std::string unused = "/PIONEER/USBANLZ/P0ZZ/0000ZZZZ/ANLZ0000.DAT";
    write(file(unused), "x");
    const auto scan = [&](const std::string &with) {
        write(pdb, with);
        return infrastructure::cleanup::scanUnusedFiles(pathToUtf8(stick), {},
                                                        application::CancellationToken::none(), 0);
    };
    // The files the lost tracks use are in the bytes all the same, and were
    // not offered before either; what else is wrong with the file nobody
    // knows (#568).
    const auto page = scan(ofAnotherTable(bytes, placeOf(bytes, "Zztitle03")));
    assert(!page.usable && !page.refusal.empty() && page.files.empty());
    const auto title = scan(overrun(bytes, "Zztitle03"));
    if (!title.refusal.empty()) {
        std::cerr << "refused: " << title.refusal << "\n";
    }
    assert(title.usable && title.files.size() == 1 && title.files.front().relativePath == unused.substr(1)
           && "the one file nobody names, and none of a track's");
    for (const std::string &text : {added(3).pathOnStick, added(3).analyzePath, added(3).artworkPath}) {
        const auto refused = scan(overrun(bytes, text));
        assert(!refused.usable && !refused.refusal.empty() && refused.files.empty());
    }
    std::cout << "Free Up Space beside a damaged text OK\n";
}

// A text that ends where the index of its page's rows begins is whole, one
// that ends a byte later is not: it runs into the index.
void rowsEndCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    using Track = domain::Track;
    // The last row of its page: nothing but free space up to the index.
    const int last = kAdded - 1;
    const std::string n = number(last);
    const struct
    {
        std::string text;
        std::function<const std::string &(const Track &)> value;
        std::function<bool(const Track &)> unread;
    } texts[] = {
        {"Zztitle" + n, [](const Track &t) -> const std::string & { return t.title; },
         [](const Track &t) { return t.namesUnread; }},
        {"Zzartist" + n, [](const Track &t) -> const std::string & { return t.artist; },
         [](const Track &t) { return t.namesUnread; }},
        {"Zzalbum" + n, [](const Track &t) -> const std::string & { return t.album; },
         [](const Track &t) { return t.namesUnread; }},
        {"Zzgenre" + n, [](const Track &t) -> const std::string & { return t.genre; },
         [](const Track &t) { return t.genreUnread; }},
        {"Zzkey" + n, [](const Track &t) -> const std::string & { return t.key; },
         [](const Track &t) { return t.keyUnread; }},
        {added(last).artworkPath, [](const Track &t) -> const std::string & { return t.artworkPath; },
         [](const Track &t) { return t.artworkUnread; }},
    };
    const auto id = static_cast<std::uint32_t>(std::stoul(whole.added(last)->sourceId));
    for (const auto &text : texts) {
        std::size_t at = placeOf(bytes, text.text);
        const std::size_t page = at / kPageSize * kPageSize;
        const std::size_t rows = u32At(bytes, page + 24) & 0x1fff;
        const std::size_t rowsEnd = page + kPageSize - 2 * rows - 4 * ((rows + 15) / 16);
        // The index starts with where this row is. Moved on to where that
        // byte is no letter: read as text, 0x80 and up would fail by itself.
        std::string moved = bytes;
        const std::size_t offset = u32At(bytes, rowsEnd) & 0xffff;
        const std::size_t row = page + 40 + offset;
        assert(row < at && at - row < 256 && "the last row of its page");
        if ((offset & 0x80) != 0) {
            const std::size_t end = bytes.find_last_not_of('\0', rowsEnd - 1) + 1;  // of the row's last text
            const std::size_t to = (offset + (end - row) + 0xff) / 0x100 * 0x100;
            assert(page + 40 + to + (end - row) < rowsEnd);
            moved.replace(page + 40 + to, end - row, bytes, row, end - row);
            moved.replace(row, end - row, end - row, '\0');
            moved[rowsEnd] = static_cast<char>(to & 0xff);
            moved[rowsEnd + 1] = static_cast<char>(to >> 8);
            at += to - offset;
        }
        for (const std::size_t past : {0, 1}) {
            const std::size_t size = rowsEnd + past - at;
            std::string with = moved;
            with[at] = LongAscii;
            with[at + 1] = static_cast<char>(size & 0xff);
            with[at + 2] = static_cast<char>(size >> 8);
            const Read read = readWith(pdb, with);
            assert(!read.damage.any() && read.tracks.size() == whole.tracks.size());
            othersAreWhole(read, whole, text.text, last);
            const Track *t = read.added(last);
            assert(t);
            if (text.unread(*t) != (past == 1) || text.value(*t).empty() != (past == 1)) {
                std::cerr << text.text << ", " << past << " past the rows: " << text.value(*t).size() << " bytes, unread "
                          << text.unread(*t) << "\n";
                assert(false && "whole up to the index, damaged past it");
            }
            // The key of one track, looked up on its own, as the list has it.
            const auto files =
                infrastructure::rekordbox::findTrackFiles(pathToUtf8(pdb.parent_path().parent_path()), id, true);
            assert(files && files->key.value_or("") == t->key);
        }
    }
    std::cout << "texts up to the row index and past it OK\n";
}

// What fails beside the file is no damage of it: it stops the read, and no
// track is both listed and counted as left out.
void failingProgressCase(const fs::path &pdb, const std::string &bytes)
{
    struct Failing : application::ProgressReporter
    {
        void start(const std::string &, std::size_t) override {}
        void tick(std::size_t current) override
        {
            if (current == 5) {
                throw std::runtime_error("no bar");
            }
        }
        void finish() override {}
        void warn(const std::string &) override {}
    } failing;
    write(pdb, bytes);
    KaitaiRekordboxReader reader(pathToUtf8(pdb.parent_path().parent_path()));
    reader.setTolerateDamagedEntries(true);
    reader.setProgressReporter(failing);
    std::string said;
    try {
        (void)reader.readTracks();
    } catch (const std::exception &e) {
        said = e.what();
    }
    assert(said == "no bar" && !reader.damage().any());
    std::cout << "a progress that fails OK\n";
}

// A page in the chain of a table that says it is of another one (#568): its
// rows parsed as nothing, and nobody said that they were missing.
void foreignPageCase(const fs::path &pdb, const std::string &bytes, const Read &whole)
{
    const std::string pioneer = pathToUtf8(pdb.parent_path().parent_path());
    const std::size_t place = placeOf(bytes, "Zztitle03");
    const std::string damaged = ofAnotherTable(bytes, place);
    // And one that says it is another page.
    std::string misplaced = bytes;
    misplaced[place / kPageSize * kPageSize + 4] ^= '\x40';
    // And one that says it is an index page, which would hold no rows.
    std::string noRows = bytes;
    noRows[place / kPageSize * kPageSize + 27] |= '\x40';
    for (const std::string &with : {damaged, misplaced, noRows}) {
        const Read read = readWith(pdb, with);
        assert(read.damage.tracksUncounted && read.damage.tracksMissing() && read.damage.tracksLeftOut == 0
               && read.damage.playlistsUnread.empty());
        assert(!read.added(3) && !read.tracks.empty() && read.tracks.size() < whole.tracks.size());
        for (const domain::Track &now : read.tracks) {
            assert(std::any_of(whole.tracks.begin(), whole.tracks.end(),
                               [&](const auto &was) { return was.sourceId == now.sourceId && was.title == now.title; }));
        }
        try {
            (void)KaitaiRekordboxReader(pioneer).readTracks();
            assert(false && "a whole read stops");
        } catch (const domain::CatalogDamaged &e) {
            assert(std::string(e.what())
                   == "Some tracks in export.pdb could not be read, because part of its track list is damaged. "
                      "Export your library from rekordbox again.");
        }
        // The tracks that are listed still have their files, one asked for
        // on the lost page is not found.
        const auto id = [&](int i) { return static_cast<std::uint32_t>(std::stoul(whole.added(i)->sourceId)); };
        assert(read.added(kAdded - 1) && infrastructure::rekordbox::findTrackFiles(pioneer, id(kAdded - 1), true));
        assert(!infrastructure::rekordbox::findTrackFiles(pioneer, id(3), true));
    }

    // The page a table's chain starts with holds no rows, and is asked too.
    for (std::size_t entry = 28; entry < 28 + 16 * u32At(bytes, 8); entry += 16) {
        if (u32At(bytes, entry) == 0) {
            const Read read = readWith(pdb, ofAnotherTable(bytes, kPageSize * u32At(bytes, entry + 8)));
            assert(read.damage.tracksUncounted && read.tracks.size() == whole.tracks.size());
        }
    }

    // The names on a lost page are unread, on every track that has one.
    const Read artists = readWith(pdb, ofAnotherTable(bytes, placeOf(bytes, "Zzartist03")));
    assert(!artists.damage.any() && artists.tracks.size() == whole.tracks.size());
    assert(artists.added(3) && artists.added(3)->artist.empty() && artists.added(3)->namesUnread);

    // Playlists: unread, all of them.
    const Read lists = readWith(pdb, ofAnotherTable(bytes, placeOf(bytes, "Zzlist")));
    assert(!lists.damage.playlistsUnread.empty() && !lists.damage.tracksMissing()
           && lists.tracks.size() == whole.tracks.size());

    // Nothing is written into it: what Seabass cannot see it would write
    // twice, or leave pointing at nothing.
    write(pdb, damaged);
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        bool refused = false;
        try {
            (void)writer.addTrack(added(3));  // on the lost page already
            refused = !writer.commit();
        } catch (const std::exception &) {
            refused = true;
        }
        assert(refused && "a track the list lost is not added a second time");
    }
    {
        // An edit of a table that is whole.
        PdbRowWriter writer(pathToUtf8(pdb));
        (void)writer.createPlaylist(0, "Zzother", false);
        assert(!writer.commit());
        const std::string why = "Part of the rekordbox library on this stick is damaged, so nothing was changed in "
                                "it. Export to the stick again from rekordbox.";
        if (writer.commitRefusal() != why || writer.notWrittenText() != "Could not write export.pdb. " + why
            || writer.notWrittenText("\"T\"") != "Could not write export.pdb for \"T\". " + why) {
            std::cerr << "said: " << writer.commitRefusal() << "\n";
            assert(false && "the refusal says what is wrong and what to do");
        }
    }
    assert(bytesOf(pdb) == damaged);
    {
        // The removal of Clean Up, stopped by a page of a table it has no
        // use for.
        const std::string artistsDamaged = ofAnotherTable(bytes, placeOf(bytes, "Zzartist03"));
        write(pdb, artistsDamaged);
        std::string said;
        try {
            infrastructure::rekordbox::RekordboxCleanupWriter(pioneer).removeTrackReplacingWith(
                whole.added(4)->sourceId, whole.added(5)->sourceId);
        } catch (const std::exception &e) {
            said = e.what();
        }
        if (said.find("Could not write export.pdb. Part of the rekordbox library on this stick is damaged") != 0) {
            std::cerr << "said: " << said << "\n";
            assert(false && "Clean Up says why");
        }
        assert(bytesOf(pdb) == artistsDamaged);
    }
    std::cout << "a page of another table OK\n";
}

// Every export.pdb of the fixtures, as rekordbox and Seabass wrote them:
// none has such a page, and none is refused.
void healthyFilesCase(const fs::path &fixtures, const fs::path &scratch)
{
    int read = 0;
    for (const auto &entry : fs::recursive_directory_iterator(fixtures)) {
        const std::string name = pathToUtf8(entry.path().filename());
        if (entry.path().extension() != ".pdb" || name.rfind("exportExt", 0) == 0) {
            continue;
        }
        const Read one = readWith(scratch / "healthy" / "PIONEER" / "rekordbox" / "export.pdb", bytesOf(entry.path()));
        if (one.damage.any()) {
            std::cerr << pathToUtf8(entry.path()) << ": " << domain::catalogDamageText(one.damage) << "\n";
            assert(false && "a healthy export.pdb is not called damaged");
        }
        ++read;
    }
    assert(read >= 14);
    std::cout << read << " healthy files OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: pdb_damaged_text_test <tests/fixtures/testshark_t73>\n";
        return 2;
    }
    const fs::path scratch = testing::scratchRoot() / "seabass_pdb_damaged_text_test";
    fs::remove_all(scratch);
    const fs::path pdb = makeStick(pathFromUtf8(argv[1]), scratch / "stick");
    const std::string bytes = bytesOf(pdb);
    const Read whole = readWith(pdb, bytes);
    assert(!whole.damage.any() && whole.tracks.size() == kFixtureTracks + kAdded);
    titleCase(pdb, bytes, whole);
    otherTrackTextsCase(pdb, bytes, whole);
    lookupTablesCase(pdb, bytes, whole);
    playlistCase(pdb, bytes, whole);
    unusedFilesCase(pdb, bytes);
    rowsEndCase(pdb, bytes, whole);
    failingProgressCase(pdb, bytes);
    foreignPageCase(pdb, bytes, whole);
    healthyFilesCase(pathFromUtf8(argv[1]).parent_path(), scratch);
    fs::remove_all(scratch);
    return 0;
}
