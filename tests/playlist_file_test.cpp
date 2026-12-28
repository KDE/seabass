// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Tests for the playlist file parser and resolver (#461 S1). Everything is
// pure: bytes in, facts handed in, no disk, no Qt. The path folding is the
// real normalizedPathKey the import uses, not a stand-in.

#include "application/path_key.hpp"
#include "domain/playlist_file.hpp"

#include <cassert>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace seabass::domain;

namespace {

ResolveFacts baseFacts(std::vector<std::string> candidates, std::vector<std::string> roots = {})
{
    ResolveFacts f;
    f.candidates = std::move(candidates);
    f.roots = std::move(roots);
    f.pathKey = [](const std::string &p) { return seabass::application::normalizedPathKey(p); };
    return f;
}

ParsedPlaylist m3u(const std::string &text)
{
    return parseM3u(text, PlaylistFormat::M3u8);
}

ParsedPlaylist listOf(std::vector<std::string> locations)
{
    ParsedPlaylist p;
    p.format = PlaylistFormat::M3u8;
    int n = 1;
    for (auto &l : locations) {
        PlaylistEntryText e;
        e.location = std::move(l);
        e.line = n++;
        p.entries.push_back(std::move(e));
    }
    return p;
}

void testFormats()
{
    assert(playlistFormatOf("/a/b.M3U") == PlaylistFormat::M3u);
    assert(playlistFormatOf("x.m3u8") == PlaylistFormat::M3u8);
    assert(playlistFormatOf("x.PLS") == PlaylistFormat::Pls);
    assert(playlistFormatOf("x.xspf") == PlaylistFormat::Xspf);
    assert(!playlistFormatOf("x.mp3"));
    assert(!playlistFormatOf("m3u"));
    assert(isPlaylistFileExtension("a/b.pls"));
    assert(!isPlaylistFileExtension("a/b.flac"));
}

void testDecode()
{
    {
        const auto d = decodePlaylistText("\xEF\xBB\xBF" "abc", PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Utf8Bom);
        assert(d.utf8 == "abc");
    }
    {
        const auto d = decodePlaylistText(std::string("\xFF\xFE" "a\0b\0", 6), PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Utf16Le);
        assert(d.utf8 == "ab");
    }
    {
        const auto d = decodePlaylistText(std::string("\xFE\xFF\0" "a\0" "b", 6), PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Utf16Be);
        assert(d.utf8 == "ab");
    }
    {
        // U+1F3B5 as a surrogate pair, little endian: D83C DFB5.
        const auto d = decodePlaylistText(std::string("\xFF\xFE\x3C\xD8\xB5\xDF", 6), PlaylistFormat::M3u);
        assert(d.utf8 == "\xF0\x9F\x8E\xB5");
    }
    {
        const auto d = decodePlaylistText("caf\xC3\xA9", PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Utf8 && !d.guessed && d.utf8 == "caf\xC3\xA9");
    }
    {
        // 0xE9 alone is not UTF-8: Windows-1252, "é". Not a guess for .m3u.
        const auto d = decodePlaylistText("caf\xE9", PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Windows1252);
        assert(!d.guessed);
        assert(d.utf8 == "caf\xC3\xA9");
    }
    {
        const auto d = decodePlaylistText("caf\xE9", PlaylistFormat::Pls);
        assert(d.encoding == TextEncoding::Windows1252 && !d.guessed);
    }
    {
        const auto d = decodePlaylistText("caf\xE9", PlaylistFormat::M3u8);
        assert(d.encoding == TextEncoding::Windows1252 && d.guessed);
        const auto x = decodePlaylistText("caf\xE9", PlaylistFormat::Xspf);
        assert(x.guessed);
    }
    {
        // The 0x80..0x9F block is where 1252 differs from Latin-1.
        const auto d = decodePlaylistText("\x80\x93x\x94", PlaylistFormat::M3u);
        assert(d.utf8 == "\xE2\x82\xAC\xE2\x80\x9Cx\xE2\x80\x9D");
    }
    {
        // Overlong and surrogate encodings are not UTF-8.
        const auto d = decodePlaylistText("\xC0\xAF", PlaylistFormat::M3u);
        assert(d.encoding == TextEncoding::Windows1252);
        const auto s = decodePlaylistText("\xED\xA0\x80", PlaylistFormat::M3u);
        assert(s.encoding == TextEncoding::Windows1252);
    }
    {
        const auto d = decodePlaylistText(std::string("ab\0cd", 5), PlaylistFormat::M3u);
        assert(d.utf8 == "ab");
    }
}

void testM3u()
{
    {
        const auto p = m3u("#EXTM3U\r\n#PLAYLIST:Friday Set\r\n#EXTINF:215,Artist - Song\r\n/m/a.mp3\r\n/m/b.mp3\r\n");
        assert(p.refusal.empty());
        assert(p.titleTag == "Friday Set");
        assert(p.entries.size() == 2);
        assert(p.entries[0].location == "/m/a.mp3");
        assert(p.entries[0].displayTitle == "Artist - Song");
        assert(p.entries[0].durationSeconds == 215);
        assert(p.entries[0].line == 4);
        // The EXTINF belongs to the next path line only.
        assert(p.entries[1].displayTitle.empty());
        assert(p.entries[1].durationSeconds == -1);
        assert(p.entries[1].line == 5);
    }
    {
        // CR alone and LF alone both end a line.
        assert(m3u("/a.mp3\r/b.mp3\r").entries.size() == 2);
        assert(m3u("/a.mp3\n/b.mp3").entries.size() == 2);
        assert(m3u("/a.mp3\r\n\r\n/b.mp3\r\n").entries[1].line == 3);
    }
    {
        // Trailing blanks go, a leading space stays (it can be part of a name).
        const auto p = m3u(" a.mp3 \t\n");
        assert(p.entries.size() == 1 && p.entries[0].location == " a.mp3");
    }
    {
        // Bad durations are -1.
        assert(m3u("#EXTINF:-1,Live\n/a.mp3\n").entries[0].durationSeconds == -1);
        assert(m3u("#EXTINF:12x,T\n/a.mp3\n").entries[0].durationSeconds == -1);
        assert(m3u("#EXTINF:99999999999,T\n/a.mp3\n").entries[0].durationSeconds == -1);
        assert(m3u("#EXTINF:90, Title \n/a.mp3\n").entries[0].displayTitle == "Title");
    }
    {
        // Other comments are skipped, a BOM is read through.
        const auto p = parseM3u("\xEF\xBB\xBF#EXTM3U\n# a comment\n/a.mp3\n", PlaylistFormat::M3u);
        assert(p.encoding == TextEncoding::Utf8Bom);
        assert(p.entries.size() == 1 && p.entries[0].line == 3);
    }
    {
        const auto p = m3u("#EXTM3U\n#EXT-X-VERSION:3\nhttp://x/seg1.ts\n");
        assert(p.refusal == "This playlist points to an internet stream, not to music files. Pick a playlist of files on disk.");
        assert(p.entries.empty());
        assert(!m3u("#ext-x-targetduration:5\n/a.mp3\n").refusal.empty());
    }
    {
        assert(m3u("").refusal == "This playlist file has no entries. Pick another file, or export the playlist again.");
        assert(m3u("#EXTM3U\n# nothing\n\n").refusal == "This playlist file has no entries. Pick another file, or export the playlist again.");
    }
}

void testPls()
{
    {
        const auto p = parsePls("[Playlist]\r\n; note\r\nFile2=/m/b.mp3\r\nTitle2=Second\r\nLength2=200\r\n"
                                "File1=/m/a.mp3\r\ntitle1= First \r\nLENGTH1=-1\r\nNumberOfEntries=2\r\n");
        assert(p.refusal.empty());
        assert(p.entries.size() == 2);
        assert(p.entries[0].location == "/m/a.mp3");
        assert(p.entries[0].displayTitle == "First");
        assert(p.entries[0].durationSeconds == -1);
        assert(p.entries[0].line == 6);
        assert(p.entries[1].location == "/m/b.mp3");
        assert(p.entries[1].durationSeconds == 200);
    }
    {
        // Numeric order, not text order: 10 after 9.
        const auto p = parsePls("[playlist]\nFile10=/j.mp3\nFile9=/i.mp3\n");
        assert(p.entries.size() == 2 && p.entries[0].location == "/i.mp3");
    }
    {
        // A later FileN wins.
        const auto p = parsePls("[playlist]\nFile1=/one.mp3\nFile1=/two.mp3\n");
        assert(p.entries.size() == 1 && p.entries[0].location == "/two.mp3");
        assert(p.entries[0].line == 3);
    }
    {
        // Keys outside the section are ignored.
        const auto p = parsePls("File1=/x.mp3\n[playlist]\nFile1=/y.mp3\n[other]\nFile2=/z.mp3\n");
        assert(p.entries.size() == 1 && p.entries[0].location == "/y.mp3");
    }
    assert(parsePls("File1=/x.mp3\n").refusal == "This file has no [playlist] section, so it is not a playlist. Pick another file.");
    assert(parsePls("[playlist]\nNumberOfEntries=0\n").refusal == "This playlist file has no entries. Pick another file, or export the playlist again.");
}

void testClassify()
{
    auto is = [](const char *raw, LocationKind k, const char *path) {
        const auto l = classifyLocation(raw);
        if (l.kind != k || l.path != path) {
            std::cerr << "classify " << raw << " -> " << int(l.kind) << " '" << l.path << "'\n";
        }
        assert(l.kind == k && l.path == path);
    };
    is("", LocationKind::Empty, "");
    is("/Music/a.mp3", LocationKind::PosixAbsolute, "/Music/a.mp3");
    is("C:\\Music\\a.mp3", LocationKind::WindowsDrive, "C:/Music/a.mp3");
    is("d:/x.mp3", LocationKind::WindowsDrive, "d:/x.mp3");
    is("C:x.mp3", LocationKind::WindowsDrive, "C:/x.mp3");
    is("\\\\nas\\share\\a.mp3", LocationKind::Unc, "//nas/share/a.mp3");
    is("sub\\a.mp3", LocationKind::Relative, "sub/a.mp3");
    is("../a.mp3", LocationKind::Relative, "../a.mp3");
    is("file:///Music/a%20b.mp3", LocationKind::PosixAbsolute, "/Music/a b.mp3");
    is("file://localhost/Music/a.mp3", LocationKind::PosixAbsolute, "/Music/a.mp3");
    is("file:///C:/Music/a.mp3", LocationKind::WindowsDrive, "C:/Music/a.mp3");
    is("file://nas/share/a.mp3", LocationKind::Unc, "//nas/share/a.mp3");
    is("file:a/b.mp3", LocationKind::Relative, "a/b.mp3");
    is("http://x.example/a.mp3", LocationKind::Stream, "http://x.example/a.mp3");
    is("mms://x/y", LocationKind::Stream, "mms://x/y");
    // A title with a colon is not a scheme.
    is("Artist: Title/x.mp3", LocationKind::Relative, "Artist: Title/x.mp3");

    assert(percentDecode("a%20b") == "a b");
    assert(percentDecode("a%41") == "aA");
    assert(percentDecode("a%4") == "a%4");
    assert(percentDecode("a%zz") == "a%zz");
    assert(percentDecode("100%") == "100%");
}

void testJoin()
{
    assert(lexicallyJoined("/m/pl", "a.mp3") == "/m/pl/a.mp3");
    assert(lexicallyJoined("/m/pl", "../x/./a.mp3") == "/m/x/a.mp3");
    assert(lexicallyJoined("/m/pl", "..\\a.mp3") == "/m/a.mp3");
    assert(lexicallyJoined("/m", "../../../a.mp3") == "/a.mp3");
    assert(lexicallyJoined("C:/m", "../../a.mp3") == "C:/a.mp3");
    assert(lexicallyJoined("//srv/share/m", "../../../a.mp3") == "//srv/share/a.mp3");
    assert(lexicallyJoined("/m//pl/./x", "") == "/m/pl/x");
}

void testResolveBasics()
{
    auto f = baseFacts({"/m/a.mp3", "/m/Sub/B.mp3", "/m/dup/c.mp3", "/m/dup/C.mp3"});
    const auto p = listOf({"/m/a.mp3",       // exact
                           "/m/sub/b.mp3",   // folded, one fit
                           "/m/dup/c.mp3",   // exact (wins over the folded twin)
                           "/m/DUP/c.mp3",   // folded, two fits
                           "http://x/y.mp3", // stream
                           "",               // empty
                           "/m/gone.mp3",    // missing
                           "/m/other.m3u",   // nested playlist
                           "/m/a.mp3"});     // duplicate of the first
    const auto r = resolvePlaylist("/lists/Friday; Set.m3u8", p, f);
    assert(r.name == "Friday, Set");
    assert(r.entries.size() == p.entries.size());
    assert(r.entries[0].match == EntryMatch::Exact && r.entries[0].sourceFile == "/m/a.mp3");
    assert(r.entries[1].match == EntryMatch::Folded && r.entries[1].sourceFile == "/m/Sub/B.mp3");
    assert(r.entries[2].match == EntryMatch::Exact && r.entries[2].sourceFile == "/m/dup/c.mp3");
    assert(r.entries[3].match == EntryMatch::Unsure);
    assert(r.entries[3].unsureOf.size() == 2);
    assert(r.entries[4].match == EntryMatch::Stream);
    assert(r.entries[5].match == EntryMatch::Missing);
    assert(r.entries[6].match == EntryMatch::Missing);
    assert(r.entries[7].match == EntryMatch::NestedPlaylist && r.entries[7].sourceFile.empty());
    assert(r.entries[8].match == EntryMatch::Duplicate && r.entries[8].sourceFile == "/m/a.mp3");
    const std::vector<std::string> members = {"/m/a.mp3", "/m/Sub/B.mp3", "/m/dup/c.mp3"};
    assert(r.members() == members);

    // Duplicates and missing entries stay visible, and the counts add up to
    // the parsed total.
    std::size_t sum = 0;
    for (auto m : {EntryMatch::Exact, EntryMatch::Folded, EntryMatch::ViaLink, EntryMatch::Rebased,
                   EntryMatch::Outside, EntryMatch::Missing, EntryMatch::Unsure, EntryMatch::Stream,
                   EntryMatch::Duplicate, EntryMatch::NestedPlaylist}) {
        sum += r.count(m);
    }
    assert(sum == p.entries.size());
    assert(r.count(EntryMatch::Duplicate) == 1 && r.count(EntryMatch::Missing) == 2);
    assert(r.count(EntryMatch::NestedPlaylist) == 1);
}

void testNestedNeverFollowed()
{
    // Even when the nested playlist is one of the candidates, it is only counted.
    auto f = baseFacts({"/m/a.mp3", "/m/other.m3u", "/m/o.pls", "/m/x.xspf"});
    const auto r = resolvePlaylist("/m/main.m3u", listOf({"other.m3u", "o.PLS", "x.xspf", "a.mp3"}), f);
    assert(r.count(EntryMatch::NestedPlaylist) == 3);
    assert(r.members().size() == 1 && r.members()[0] == "/m/a.mp3");
}

void testRelative()
{
    auto f = baseFacts({"/m/pl/a.mp3", "/m/b.mp3"});
    const auto r = resolvePlaylist("/m/pl/x.m3u", listOf({"a.mp3", "../b.mp3", "sub\\..\\a.mp3"}), f);
    assert(r.entries[0].match == EntryMatch::Exact);
    assert(r.entries[1].match == EntryMatch::Exact && r.entries[1].sourceFile == "/m/b.mp3");
    assert(r.entries[2].match == EntryMatch::Duplicate);
}

// A path from the root of the drive the playlist is on (Windows).
void testRootOfItsDrive()
{
    auto f = baseFacts({"D:/Music/a.mp3"});
    std::vector<std::string> asked;
    f.exists = [&asked](const std::string &p) {
        asked.push_back(p);
        return p == "D:/Other/b.mp3";
    };
    const auto r = resolvePlaylist("D:\\Lists\\x.m3u", listOf({"\\Music\\a.mp3", "\\Other\\b.mp3", "/Other/c.mp3"}), f);
    assert(r.entries[0].match == EntryMatch::Exact && r.entries[0].sourceFile == "D:/Music/a.mp3");
    assert(r.entries[1].match == EntryMatch::Outside && r.entries[1].sourceFile == "D:/Other/b.mp3");
    assert(r.entries[2].match == EntryMatch::Missing);
    for (const std::string &p : asked) {
        assert(p.rfind("D:/", 0) == 0);
    }
    // From another system it is the computer's root, as ever.
    const auto posix = resolvePlaylist("/lists/x.m3u", listOf({"/Music/a.mp3"}), baseFacts({"/Music/a.mp3"}));
    assert(posix.entries[0].match == EntryMatch::Exact);
}

void testViaLinkAndOutside()
{
    auto f = baseFacts({"/stick/real/a.mp3"});
    f.canonical = [](const std::string &p) {
        return p == "/home/me/link/a.mp3" ? std::string("/stick/real/a.mp3") : p;
    };
    f.exists = [](const std::string &p) { return p == "/home/me/link/a.mp3" || p == "/elsewhere/z.mp3"; };
    f.sizeOf = [](const std::string &p) { return p == "/elsewhere/z.mp3" ? std::uint64_t(1234) : 0; };
    const auto r = resolvePlaylist("/lists/x.m3u", listOf({"/home/me/link/a.mp3", "/elsewhere/z.mp3", "/nowhere.mp3"}), f);
    assert(r.entries[0].match == EntryMatch::ViaLink && r.entries[0].sourceFile == "/stick/real/a.mp3");
    assert(r.entries[1].match == EntryMatch::Outside);
    assert(r.entries[1].sourceFile == "/elsewhere/z.mp3" && r.entries[1].sizeBytes == 1234);
    assert(r.entries[2].match == EntryMatch::Missing);
    // Outside and ViaLink are only marked: neither is an ordinary member.
    assert(r.members().empty());
    assert(entryNeedsCheck(EntryMatch::ViaLink) && entryNeedsCheck(EntryMatch::Outside));
    assert(!entryIsOrdinary(EntryMatch::ViaLink) && !entryIsOrdinary(EntryMatch::Outside));
    const std::vector<std::string> marked = {"/stick/real/a.mp3"};
    assert(r.checkMembers() == marked);
}

void testOrdinaryAndCheck()
{
    for (auto m : {EntryMatch::Exact, EntryMatch::Folded}) {
        assert(entryIsOrdinary(m) && !entryNeedsCheck(m));
    }
    for (auto m : {EntryMatch::Rebased, EntryMatch::ViaLink, EntryMatch::Outside, EntryMatch::Unsure}) {
        assert(!entryIsOrdinary(m) && entryNeedsCheck(m));
    }
    for (auto m : {EntryMatch::Missing, EntryMatch::Stream, EntryMatch::Duplicate, EntryMatch::NestedPlaylist}) {
        assert(!entryIsOrdinary(m) && !entryNeedsCheck(m));
    }
    // A rebased entry is a "please check" one, not an ordinary member.
    auto f = baseFacts({"/mnt/music/Rock/a.mp3", "/mnt/music/Pop/b.mp3"}, {"/mnt/music"});
    const auto r = resolvePlaylist("/lists/x.m3u", listOf({"/old/Rock/a.mp3", "/old/Pop/b.mp3", "/mnt/music/Pop/b.mp3"}), f);
    assert(r.count(EntryMatch::Rebased) >= 1);
    for (const auto &e : r.entries) {
        if (e.match == EntryMatch::Rebased) {
            for (const auto &m : r.members()) {
                assert(m != e.sourceFile);
            }
            bool found = false;
            for (const auto &m : r.checkMembers()) {
                found = found || m == e.sourceFile;
            }
            assert(found);
        }
    }
}

void testRebase()
{
    const std::vector<std::string> cands = {"/mnt/music/Rock/a.mp3", "/mnt/music/Rock/b.mp3", "/mnt/music/Pop/c.mp3",
                                            "/mnt/music/Odd/d.mp3"};
    {
        // Two entries agree on "C:/Users/me/Music" -> "/mnt/music": a third
        // one with a one-component tail follows the same prefix.
        auto f = baseFacts(cands, {"/mnt/music"});
        const auto r = resolvePlaylist("/lists/x.m3u",
                                       listOf({"C:\\Users\\me\\Music\\Rock\\a.mp3", "C:\\Users\\me\\Music\\Rock\\b.mp3",
                                               "C:\\Users\\me\\Music\\Pop\\c.mp3", "C:\\Users\\me\\Music\\nothere.mp3"}),
                                       f);
        assert(r.entries[0].match == EntryMatch::Rebased && r.entries[0].sourceFile == "/mnt/music/Rock/a.mp3");
        assert(r.entries[1].match == EntryMatch::Rebased);
        assert(r.entries[2].match == EntryMatch::Rebased && r.entries[2].sourceFile == "/mnt/music/Pop/c.mp3");
        assert(r.entries[3].match == EntryMatch::Missing);
    }
    {
        // One vote only, among several entries: below the threshold, nothing is rebased.
        auto f = baseFacts(cands, {"/mnt/music"});
        const auto r = resolvePlaylist("/lists/x.m3u",
                                       listOf({"C:\\Users\\me\\Music\\Rock\\a.mp3", "C:\\Users\\me\\Music\\nothere.mp3"}), f);
        assert(r.entries[0].match == EntryMatch::Missing);
        assert(r.count(EntryMatch::Rebased) == 0);
    }
    {
        // A list of exactly one entry is allowed one vote.
        auto f = baseFacts(cands, {"/mnt/music"});
        const auto r = resolvePlaylist("/lists/x.m3u", listOf({"C:\\Users\\me\\Music\\Rock\\a.mp3"}), f);
        assert(r.entries[0].match == EntryMatch::Rebased);
    }
    {
        // Two votes for one prefix; an entry under a different prefix stays Missing.
        auto f = baseFacts(cands, {"/mnt/music"});
        const auto r = resolvePlaylist("/lists/x.m3u",
                                       listOf({"/old/Rock/a.mp3", "/old/Rock/b.mp3", "/else/where/Odd/d.mp3"}), f);
        assert(r.entries[0].match == EntryMatch::Rebased);
        assert(r.entries[1].match == EntryMatch::Rebased);
        assert(r.entries[2].match == EntryMatch::Missing);
    }
    {
        // Relative and empty entries never rebase.
        auto f = baseFacts(cands, {"/mnt/music"});
        const auto r = resolvePlaylist("/lists/x.m3u", listOf({"Rock/a.mp3", "Rock/b.mp3"}), f);
        assert(r.count(EntryMatch::Rebased) == 0);
    }
}

void testDuplicateAcrossSteps()
{
    // The same file by an exact entry and by a rebased one.
    // Two rebase votes are needed, so a second old entry (b.mp3) backs the prefix.
    auto f = baseFacts({"/mnt/music/Rock/a.mp3", "/mnt/music/Rock/b.mp3"}, {"/mnt/music"});
    const auto r = resolvePlaylist("/lists/x.m3u",
                                   listOf({"/mnt/music/Rock/a.mp3", "/old/Rock/a.mp3", "/old/Rock/b.mp3"}), f);
    assert(r.entries[0].match == EntryMatch::Exact);
    assert(r.entries[1].match == EntryMatch::Duplicate);
    assert(r.entries[1].sourceFile == "/mnt/music/Rock/a.mp3");
}

void testResolveThrows()
{
    bool threw = false;
    try {
        ResolveFacts none;
        resolvePlaylist("/a.m3u", listOf({"/x.mp3"}), none);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);
    threw = false;
    try {
        resolvePlaylist("lists/a.m3u", listOf({"/x.mp3"}), baseFacts({}));
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);
    // A drive path and a UNC path are absolute.
    resolvePlaylist("C:/lists/a.m3u", listOf({"/x.mp3"}), baseFacts({}));
    resolvePlaylist("\\\\nas\\s\\a.m3u", listOf({"/x.mp3"}), baseFacts({}));
}

void testLimits()
{
    // A line of exactly the limit is read; one byte more refuses the file.
    {
        const std::string ok = "/" + std::string(MaxPlaylistLineBytes - 1, 'a') + "\n";
        assert(m3u(ok).refusal.empty());
        const std::string bad = "/" + std::string(MaxPlaylistLineBytes, 'a') + "\n";
        const auto p = m3u(bad);
        assert(p.refusal == "This playlist file has a line longer than 32 KiB, so it was not read. Export the playlist again, or pick another file.");
        assert(p.entries.empty());
        assert(!parsePls("[playlist]\nFile1=" + std::string(MaxPlaylistLineBytes, 'a') + "\n").refusal.empty());
    }
    // Entries: 100,000 are fine, 100,001 refuse.
    {
        std::string text;
        for (std::size_t i = 0; i < MaxPlaylistEntries; ++i) {
            text += "/a\n";
        }
        const auto ok = m3u(text);
        assert(ok.refusal.empty() && ok.entries.size() == MaxPlaylistEntries);
        const auto bad = m3u(text + "/a\n");
        assert(bad.refusal == "This playlist file lists more than 100000 entries, so it was not read. Split it into smaller playlists, or pick another file.");
        assert(bad.entries.empty());
    }
    // File size: through parsePlaylistBytes, before any decoding.
    {
        const std::string big(MaxPlaylistFileBytes + 1, '#');
        const auto p = parsePlaylistBytes(big, PlaylistFormat::M3u);
        assert(p.refusal == "This playlist file is larger than 16 MiB, so it was not read. Export the playlist again, or pick another file.");
        assert(p.entries.empty());
        assert(!parsePlaylistBytes(big, PlaylistFormat::Pls).refusal.empty());
        std::string atLimit;
        while (atLimit.size() < MaxPlaylistFileBytes) {
            atLimit += "#\n";
        }
        assert(parsePlaylistBytes(atLimit, PlaylistFormat::M3u).refusal == "This playlist file has no entries. Pick another file, or export the playlist again.");
    }
}

void testDispatch()
{
    assert(parsePlaylistBytes("/a.mp3\n", PlaylistFormat::M3u).entries.size() == 1);
    assert(parsePlaylistBytes("[playlist]\nFile1=/a.mp3\n", PlaylistFormat::Pls).entries.size() == 1);
    const auto x = parsePlaylistBytes("<playlist/>", PlaylistFormat::Xspf);
    // XSPF needs an XML reader, which infrastructure has: the domain parser says so.
    assert(x.refusal == "This XSPF playlist is read by the file reader, not by the text parser.");
}

void testRebaseTies()
{
    // One entry, two roots that each hold the tail: nothing says which, so no rebase.
    {
        const auto r = resolvePlaylist("/lists/a.m3u", listOf({"/old/Rock/a.mp3"}),
                                       baseFacts({"/mnt/m1/Rock/a.mp3", "/mnt/m2/Rock/a.mp3"}, {"/mnt/m1", "/mnt/m2"}));
        assert(r.entries[0].match != EntryMatch::Rebased);
        assert(r.entries[0].match == EntryMatch::Missing);
    }
    // Two against two: a tie at the top is no rebase either.
    {
        const auto r = resolvePlaylist("/lists/a.m3u",
                                       listOf({"/old1/Rock/a.mp3", "/old1/Rock/b.mp3", "/old2/Pop/c.mp3", "/old2/Pop/d.mp3"}),
                                       baseFacts({"/mnt/m1/Rock/a.mp3", "/mnt/m1/Rock/b.mp3", "/mnt/m2/Pop/c.mp3", "/mnt/m2/Pop/d.mp3"},
                                                 {"/mnt/m1", "/mnt/m2"}));
        for (const auto &e : r.entries) {
            assert(e.match == EntryMatch::Missing);
        }
    }
}

void testRebaseDeepPaths()
{
    // 100 lines of a 1000 folder deep path: the work per line must not grow with the square of the depth.
    // The work is counted, not timed: every key the resolver asks for, and the bytes of those keys.
    std::string deep;
    for (int i = 0; i < 1000; ++i) {
        deep += "/a";
    }
    std::vector<std::string> lines;
    for (int i = 0; i < 100; ++i) {
        lines.push_back(deep + "/" + std::to_string(i) + ".mp3");
    }
    std::size_t keyCalls = 0;
    std::size_t keyBytes = 0;
    auto facts = baseFacts({"/mnt/music/a/0.mp3", "/mnt/music/a/1.mp3"}, {"/mnt/music"});
    facts.pathKey = [&](const std::string &p) {
        ++keyCalls;
        keyBytes += p.size();
        return seabass::application::normalizedPathKey(p);
    };
    const auto r = resolvePlaylist("/lists/a.m3u", listOf(lines), facts);
    assert(r.entries.size() == 100);
    // Linear: a handful of keys per line (measured about 6) and a few long ones. The
    // quadratic code asks about 1000 keys per line, hundreds of megabytes in all.
    assert(keyCalls < 100 * 30);
    assert(keyBytes < 8u * 1024 * 1024);
}

void testRebaseLastPartsAlike()
{
    // Two different foreign prefixes whose files are alike in their last 8 parts: they
    // disagree about where they came from, so neither is guessed.
    const std::string tail = "/x1/x2/x3/x4/x5/x6/x7/f.mp3";
    const auto r = resolvePlaylist("/lists/a.m3u", listOf({"/A" + tail, "/B" + tail}),
                                   baseFacts({"/mnt/music" + tail}, {"/mnt/music"}));
    assert(r.entries.size() == 2);
    assert(r.entries[0].match == EntryMatch::Missing);
    assert(r.entries[1].match == EntryMatch::Missing);
}

void testLocationOddities()
{
    // One slash after the scheme is still a scheme: a stream, not a folder called "http:".
    assert(classifyLocation("http:/x").kind == LocationKind::Stream);
    assert(classifyLocation("spotify:track:4uLU6hMCjMI75M1A2tKUQC").kind == LocationKind::Stream);
    // A drive path is a drive, with either slash.
    const Location d = classifyLocation("C:\\Music\\a.mp3");
    assert(d.kind == LocationKind::WindowsDrive);
    assert(d.path == "C:/Music/a.mp3");
    assert(classifyLocation("C:/Music/a.mp3").kind == LocationKind::WindowsDrive);
    // A plain path is never percent decoded, so "%2e%2e" is a name and cannot climb.
    const Location dots = classifyLocation("/m/%2e%2e/a.mp3");
    assert(dots.path == "/m/%2e%2e/a.mp3");
    const auto r = resolvePlaylist("/m/lists/a.m3u", listOf({"%2e%2e/a.mp3", "file:///m/%2e%2e/a.mp3"}),
                                   baseFacts({"/m/a.mp3"}));
    assert(r.entries[0].match == EntryMatch::Missing);
    // In a file: URL the escape is decoded and the dots collapse to /a.mp3, which is not the candidate.
    assert(r.entries[1].match != EntryMatch::Exact);
    assert(r.entries[1].match != EntryMatch::Folded);
}

void testUncNeverAsked()
{
    // A network path is never asked about: a stat on \\server can hang, or send the
    // person's login to that server. The in-memory candidates still match it.
    std::vector<std::string> asked;
    auto facts = baseFacts({"//nas/music/in.mp3"});
    facts.exists = [&](const std::string &p) {
        asked.push_back(p);
        return true;
    };
    facts.canonical = [&](const std::string &p) {
        asked.push_back(p);
        return p;
    };
    facts.sizeOf = [&](const std::string &p) {
        asked.push_back(p);
        return std::uint64_t(1);
    };
    const auto r = resolvePlaylist("/lists/a.m3u",
                                   listOf({"\\\\server\\share\\a.mp3", "//server/share/b.mp3", "file://server/share/c.mp3",
                                           "//nas/music/in.mp3", "/local/d.mp3"}),
                                   facts);
    assert(r.entries.size() == 5);
    assert(r.entries[0].match == EntryMatch::Missing);
    assert(r.entries[1].match == EntryMatch::Missing);
    assert(r.entries[2].match == EntryMatch::Missing);
    assert(r.entries[3].match == EntryMatch::Exact);
    for (const std::string &p : asked) {
        assert(p.rfind("//", 0) != 0);  // path-ok: file path on disk, not a playlist path
    }
    // The control: the seam is used for the local path, so the empty list above means something.
    assert(!asked.empty());
}

void testLimitsWhileReading()
{
    // The entry cap holds for pls numbers too, not only for the entries that come out.
    std::string text = "[playlist]\n";
    for (std::size_t i = 1; i <= MaxPlaylistEntries + 1; ++i) {
        text += "Title" + std::to_string(i) + "=x\n";
    }
    const auto p = parsePls(text);
    assert(p.refusal == "This playlist file lists more than 100000 entries, so it was not read. Split it into smaller playlists, or pick another file.");
    // Empty lines keep the numbering.
    const auto m = m3u("\n\n\n/a.mp3\n\n/b.mp3\n");
    assert(m.entries.size() == 2 && m.entries[0].line == 4 && m.entries[1].line == 6);
}

void testNulPaths()
{
    assert(classifyLocation("file:///mus/a%00b.mp3").kind == LocationKind::Empty);
    assert(classifyLocation("file://host/share/a%00.mp3").kind == LocationKind::Empty);
    // %2F is a separator after decoding.
    const auto s = classifyLocation("file:///mus/a%2Fb.mp3");
    assert(s.kind == LocationKind::PosixAbsolute && s.path == "/mus/a/b.mp3");
}

void testBomAndHints()
{
    // After a BOM the rest is checked too: bad bytes are text in 1252.
    const auto p = parseM3u("\xEF\xBB\xBF/Mus\xEF" "c/a.mp3\n", PlaylistFormat::M3u8);
    assert(p.refusal.empty() && p.entries.size() == 1);
    assert(p.entries[0].location == "/Mus\xC3\xAF" "c/a.mp3");
    assert(p.encoding == TextEncoding::Windows1252);
    // UTF-16 without a BOM, either byte order, gets a hint, not "no entries".
    const std::string le("/\0a\0.\0m\0p\0""3\0\n\0", 14);
    const std::string be("\0/\0a\0.\0m\0p\0""3\0\n", 14);
    for (const std::string &bytes : {le, be}) {
        const auto m = parseM3u(bytes, PlaylistFormat::M3u8);
        assert(m.refusal == "This file looks like UTF-16 text without a byte order mark, which Seabass cannot read. Save the playlist as UTF-8 and pick it again.");
        assert(parsePls(bytes).refusal == m.refusal);
    }
}

void testStreamLabel()
{
    // "AC:DC/x.mp3" is a folder called AC:DC, not a stream.
    assert(classifyLocation("AC:DC/x.mp3").kind == LocationKind::Relative);
}

void testUniqueName()
{
    auto key = [](const std::string &p) { return seabass::application::normalizedPathKey(p); };
    std::set<std::string> taken;
    assert(uniquePlaylistName("Set", taken, key) == "Set");
    taken.insert(key("Set"));
    assert(uniquePlaylistName("Set", taken, key) == "Set (2)");
    taken.insert(key("set (2)"));
    assert(uniquePlaylistName("Set", taken, key) == "Set (3)");
}

}  // namespace

int main(int argc, char **argv)
{
    // With a name as argument only that test runs (to look at one red line at a time).
    const std::vector<std::pair<std::string, void (*)()>> all = {
        {"testFormats", testFormats},
        {"testDecode", testDecode},
        {"testM3u", testM3u},
        {"testPls", testPls},
        {"testClassify", testClassify},
        {"testJoin", testJoin},
        {"testResolveBasics", testResolveBasics},
        {"testNestedNeverFollowed", testNestedNeverFollowed},
        {"testRelative", testRelative},
        {"testRootOfItsDrive", testRootOfItsDrive},
        {"testViaLinkAndOutside", testViaLinkAndOutside},
        {"testOrdinaryAndCheck", testOrdinaryAndCheck},
        {"testRebase", testRebase},
        {"testDuplicateAcrossSteps", testDuplicateAcrossSteps},
        {"testResolveThrows", testResolveThrows},
        {"testLimits", testLimits},
        {"testDispatch", testDispatch},
        {"testUniqueName", testUniqueName},
        {"testRebaseTies", testRebaseTies},
        {"testRebaseDeepPaths", testRebaseDeepPaths},
        {"testRebaseLastPartsAlike", testRebaseLastPartsAlike},
        {"testLocationOddities", testLocationOddities},
        {"testUncNeverAsked", testUncNeverAsked},
        {"testLimitsWhileReading", testLimitsWhileReading},
        {"testNulPaths", testNulPaths},
        {"testBomAndHints", testBomAndHints},
        {"testStreamLabel", testStreamLabel},
    };
    if (argc > 1) {
        bool found = false;
        for (const auto &[name, fn] : all) {
            if (name == argv[1]) {
                fn();
                found = true;
            }
        }
        assert(found);
    } else {
        for (const auto &[name, fn] : all) {
            fn();
        }
    }
    std::cout << "playlist_file_test: all passed\n";
    return 0;
}
