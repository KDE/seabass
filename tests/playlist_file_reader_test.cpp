// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Reading playlist files off disk (#461): XSPF through QXmlStreamReader,
// the caps, a file that changes while it is read, links in and out of the
// tree, and the rule that nothing but the playlist file is ever opened and
// a network path is never even asked about.

#include <algorithm>
#include <cassert>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "domain/playlist_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/playlist_file_reader.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "folder_link.hpp"

namespace fs = std::filesystem;
using namespace seabass::domain;
using namespace seabass::infrastructure;

namespace
{

void writeFile(const fs::path &p, const std::string &data = "x")
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << data;
}

std::string u8(const fs::path &p)
{
    return seabass::pathToGenericUtf8(p);
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string xspf(const std::string &title, const std::vector<std::string> &locations)
{
    std::string s = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\">\n";
    if (!title.empty()) {
        s += "<title>" + title + "</title>\n";
    }
    s += "<trackList>\n";
    for (const std::string &l : locations) {
        s += "<track><location>" + l + "</location></track>\n";
    }
    s += "</trackList>\n</playlist>\n";
    return s;
}

ResolvedPlaylist resolveOnDisk(const fs::path &playlist, const ParsedPlaylist &parsed, const std::vector<std::string> &candidates,
                               const fs::path &root, std::vector<std::string> *asked = nullptr)
{
    auto facts = diskResolveFacts(candidates, {u8(root)}, lower, [asked](const std::string &p) {
        if (asked) {
            asked->push_back(p);
        }
    });
    return resolvePlaylist(u8(playlist), parsed, facts);
}

// Case 1: XSPF: title, first location per track, relative URI, percent.
void testXspfBasics(const fs::path &root)
{
    writeFile(root / "music" / "a b.mp3");
    writeFile(root / "music" / "c.mp3");
    const std::string text = "<?xml version=\"1.0\"?><playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\">"
                             "<title>Friday &amp; more</title><trackList>"
                             "<track><location>../music/a%20b.mp3</location><location>../music/other.mp3</location>"
                             "<title>First</title><duration>61000</duration></track>"
                             "<track><title>No location</title></track>"
                             "<track><location>%2e%2e/music/c.mp3</location></track>"
                             "</trackList></playlist>";
    const ParsedPlaylist p = parseXspf(text);
    assert(p.refusal.empty());
    assert(p.titleTag == "Friday & more");
    assert(p.entriesWithoutFile == 1);
    assert(p.entries.size() == 2);
    assert(p.entries[0].location == "../music/a b.mp3");  // percent-decoded, first location only
    assert(p.entries[0].displayTitle == "First");
    assert(p.entries[0].durationSeconds == 61);
    assert(p.entries[1].location == "../music/c.mp3");

    const fs::path pl = root / "lists" / "friday.xspf";
    writeFile(pl, text);
    const ParsedPlaylist fromDisk = readPlaylistFile(u8(pl));
    assert(fromDisk.refusal.empty());
    assert(fromDisk.entries.size() == 2);
    const ResolvedPlaylist r = resolveOnDisk(pl, fromDisk, {u8(root / "music" / "a b.mp3"), u8(root / "music" / "c.mp3")}, root);
    assert(r.entries[0].match == EntryMatch::Exact);
    assert(r.entries[1].match == EntryMatch::Exact);
    assert(r.members().size() == 2);
    // A file: URL is decoded as well, a web address is a stream.
    const ParsedPlaylist urls = parseXspf(xspf("", {"file:///m/a%20b.mp3", "http://example.org/a%20b.mp3"}));
    assert(urls.entries.size() == 2);
    assert(classifyLocation(urls.entries[0].location).path == "/m/a b.mp3");
    assert(classifyLocation(urls.entries[1].location).kind == LocationKind::Stream);
    std::cout << "case 1 (xspf basics) OK\n";
}

// Case 2: a DTD or an entity is refused: nothing is expanded, nothing loaded.
void testXspfNoEntities(const fs::path &root)
{
    const std::string head = "<?xml version=\"1.0\"?>\n";
    const std::string body = "<playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\"><trackList>"
                             "<track><location>&e;</location></track></trackList></playlist>";
    // An external entity: the file it names must not be read.
    const fs::path secret = root / "secret.txt";
    writeFile(secret, "/secret/song.mp3");
    const std::string external = head + "<!DOCTYPE playlist [<!ENTITY e SYSTEM \"file://" + u8(secret) + "\">]>" + body;
    ParsedPlaylist p = parseXspf(external);
    assert(!p.refusal.empty());
    assert(p.entries.empty());
    // An internal entity.
    p = parseXspf(head + "<!DOCTYPE playlist [<!ENTITY e \"/x/y.mp3\">]>" + body);
    assert(!p.refusal.empty() && p.entries.empty());
    // A DTD with nothing in it.
    p = parseXspf(head + "<!DOCTYPE playlist>" + body);
    assert(!p.refusal.empty() && p.entries.empty());
    // The billion laughs: refused at the DTD, at once.
    std::string laughs = head + "<!DOCTYPE playlist [<!ENTITY a0 \"lol\">";
    for (int i = 1; i < 10; ++i) {
        std::string ref;
        for (int k = 0; k < 10; ++k) {
            ref += "&a" + std::to_string(i - 1) + ";";
        }
        laughs += "<!ENTITY a" + std::to_string(i) + " \"" + ref + "\">";
    }
    laughs += "]><playlist><trackList><track><location>&a9;</location></track></trackList></playlist>";
    p = parseXspf(laughs);
    assert(!p.refusal.empty() && p.entries.empty());
    // An entity used with no DTD at all is an error, not an expansion.
    p = parseXspf(head + body);
    assert(!p.refusal.empty() && p.entries.empty());
    // The five built-in ones are fine.
    p = parseXspf(xspf("", {"/m/a&amp;b.mp3"}));
    assert(p.refusal.empty() && p.entries.size() == 1 && p.entries[0].location == "/m/a&b.mp3");
    // Not XML, not an XSPF.
    assert(!parseXspf("not xml at all").refusal.empty());
    assert(!parseXspf("<html><body/></html>").refusal.empty());
    assert(!parseXspf(xspf("t", {})).refusal.empty());  // no entries
    assert(!parseXspf("").refusal.empty());
    assert(!parseXspf(xspf("t", {"/m/a.mp3"}).substr(0, 120)).refusal.empty());  // cut off
    std::cout << "case 2 (xspf no dtd, no entity) OK\n";
}

// Case 3: the caps.
void testCaps(const fs::path &root)
{
    // Entries: one over the cap.
    std::string many = "<?xml version=\"1.0\"?><playlist><trackList>";
    for (std::size_t i = 0; i <= MaxPlaylistEntries; ++i) {
        many += "<track><location>/a/" + std::to_string(i) + ".mp3</location></track>";
    }
    many += "</trackList></playlist>";
    assert(many.size() < MaxPlaylistFileBytes);
    ParsedPlaylist p = parseXspf(many);
    assert(!p.refusal.empty() && p.entries.empty());
    // At the cap it is fine.
    std::string atCap = "<?xml version=\"1.0\"?><playlist><trackList>";
    for (std::size_t i = 0; i < MaxPlaylistEntries; ++i) {
        atCap += "<track><location>/a/" + std::to_string(i) + ".mp3</location></track>";
    }
    atCap += "</trackList></playlist>";
    p = parseXspf(atCap);
    assert(p.refusal.empty() && p.entries.size() == MaxPlaylistEntries);
    // A text over the line cap, in a location and in a title.
    p = parseXspf(xspf("", {"/" + std::string(MaxPlaylistLineBytes + 1, 'a') + ".mp3"}));
    assert(!p.refusal.empty());
    p = parseXspf(xspf(std::string(MaxPlaylistLineBytes + 1, 'a'), {"/a.mp3"}));
    assert(!p.refusal.empty());
    p = parseXspf(xspf("", {"/" + std::string(1000, 'a') + ".mp3"}));
    assert(p.refusal.empty());
    // The file cap: refused by size before it is read.
    const fs::path big = root / "big.xspf";
    {
        std::string text = xspf("", {"/a.mp3"});
        text += std::string(MaxPlaylistFileBytes + 1 - text.size(), ' ');
        writeFile(big, text);
    }
    assert(fs::file_size(big) == MaxPlaylistFileBytes + 1);
    assert(!readPlaylistFile(u8(big)).refusal.empty());
    assert(!parseXspf(std::string(MaxPlaylistFileBytes + 1, ' ')).refusal.empty());
    const fs::path bigM3u = root / "big.m3u";
    writeFile(bigM3u, std::string(MaxPlaylistFileBytes + 1, 'a'));
    assert(!readPlaylistFile(u8(bigM3u)).refusal.empty());
    fs::remove(big);
    fs::remove(bigM3u);
    std::cout << "case 3 (caps) OK\n";
}

// Case 4: a file that changes or disappears while it is read; odd targets.
void testChanging(const fs::path &root)
{
    const fs::path pl = root / "moving.xspf";
    writeFile(pl, xspf("t", {"/a.mp3"}));
    assert(readPlaylistFile(u8(pl)).refusal.empty());
    // Grows after the bytes were in.
    ParsedPlaylist p = readPlaylistFile(u8(pl), [&] {
        std::ofstream out(pl, std::ios::binary | std::ios::app);
        out << "<!-- more -->";
    });
    assert(!p.refusal.empty() && p.entries.empty());
    // Disappears.
    writeFile(pl, xspf("t", {"/a.mp3"}));
    p = readPlaylistFile(u8(pl), [&] { fs::remove(pl); });
    assert(!p.refusal.empty() && p.entries.empty());
    // Replaced by another of the same size.
    writeFile(pl, xspf("t", {"/a.mp3"}));
    const std::string same = xspf("u", {"/b.mp3"});
    assert(same.size() == xspf("t", {"/a.mp3"}).size());
    p = readPlaylistFile(u8(pl), [&] {
        fs::last_write_time(pl, fs::file_time_type::clock::now() + std::chrono::hours(2));
        writeFile(pl, same);
        fs::last_write_time(pl, fs::file_time_type::clock::now() + std::chrono::hours(5));
    });
    assert(!p.refusal.empty() && p.entries.empty());
    // Not there at all, a folder, a file that is no playlist.
    assert(!readPlaylistFile(u8(root / "nothing.m3u")).refusal.empty());
    fs::create_directories(root / "folder.m3u");
    assert(!readPlaylistFile(u8(root / "folder.m3u")).refusal.empty());
    writeFile(root / "song.mp3");
    assert(!readPlaylistFile(u8(root / "song.mp3")).refusal.empty());
    // The same entry points still read through the S1 parsers.
    writeFile(root / "plain.m3u", "#EXTM3U\n/a/b.mp3\n");
    p = readPlaylistFile(u8(root / "plain.m3u"));
    assert(p.refusal.empty() && p.entries.size() == 1);
    std::cout << "case 4 (changing files) OK\n";
}

// Case 5: links in and out of the tree are marked, never ordinary.
void testLinks(const fs::path &root)
{
    const fs::path tree = root / "tree";
    const fs::path outside = root / "outside";
    writeFile(tree / "real.mp3");
    writeFile(tree / "plain.mp3");
    writeFile(outside / "far.mp3", "0123456789");
    if (seabass::testing::diskHoldsNoLinks(tree)) {
        std::cout << "case 5: links in and out NOT CHECKED here: this disk holds no links\n";
        // What is out of the tree by its own name is marked all the same.
        const fs::path pl = tree / "list.xspf";
        writeFile(pl, xspf("no links", {"plain.mp3", "../outside/far.mp3"}));
        const ParsedPlaylist parsed = readPlaylistFile(u8(pl));
        assert(parsed.refusal.empty() && parsed.entries.size() == 2);
        const ResolvedPlaylist r = resolveOnDisk(pl, parsed, {u8(tree / "real.mp3"), u8(tree / "plain.mp3")}, tree);
        assert(r.entries[0].match == EntryMatch::Exact);
        assert(r.entries[1].match == EntryMatch::Outside);
        assert(!entryIsOrdinary(r.entries[1].match) && entryNeedsCheck(r.entries[1].match));
        assert(r.members().size() == 1 && r.members()[0] == u8(tree / "plain.mp3"));
        assert(r.checkMembers().empty());
        return;
    }
    const std::string inLink = seabass::testing::linkFile(tree / "real.mp3", tree / "inlink.mp3");
    const std::string outLink = seabass::testing::linkFile(outside / "far.mp3", tree / "outlink.mp3");
    if (!inLink.empty() || !outLink.empty()) {
        std::cout << "case 5: no links on this system: " << inLink << outLink << "\n";
        assert(false);  // a skipped check is a failure
    }
    const fs::path pl = tree / "list.xspf";
    writeFile(pl, xspf("links", {"plain.mp3", "inlink.mp3", "outlink.mp3", "../outside/far.mp3"}));
    const ParsedPlaylist parsed = readPlaylistFile(u8(pl));
    assert(parsed.refusal.empty() && parsed.entries.size() == 4);
    // The walk reports no links, so the candidates are the real files.
    const ResolvedPlaylist r = resolveOnDisk(pl, parsed, {u8(tree / "real.mp3"), u8(tree / "plain.mp3")}, tree);
    assert(r.entries[0].match == EntryMatch::Exact);
    assert(r.entries[1].match == EntryMatch::ViaLink);
    assert(r.entries[1].sourceFile == u8(tree / "real.mp3"));
    assert(r.entries[2].match == EntryMatch::Outside);
    assert(r.entries[2].sizeBytes == 10);
    assert(r.entries[3].match == EntryMatch::Outside);
    for (std::size_t i = 1; i < 4; ++i) {
        assert(!entryIsOrdinary(r.entries[i].match));
        assert(entryNeedsCheck(r.entries[i].match));
    }
    // Only the plain one is a member; the linked file of the tree is a check.
    assert(r.members().size() == 1 && r.members()[0] == u8(tree / "plain.mp3"));
    assert(r.checkMembers().size() == 1 && r.checkMembers()[0] == u8(tree / "real.mp3"));
    std::cout << "case 5 (links in and out) OK\n";
}

// Case 6: nothing but the playlist file is opened; a network path is never asked about.
void testNeverElsewhere(const fs::path &root)
{
    const fs::path tree = root / "tree6";
    writeFile(tree / "a.mp3");
    const fs::path pl = tree / "nasty.xspf";
    writeFile(pl, xspf("nasty", {"file:///etc/passwd", "file://server/share/a.mp3", "//server/share/b.mp3", "\\\\server\\share\\c.mp3",
                                 "smb://server/share/d.mp3", "file:////server/share/e.mp3", "a.mp3"}));
    const ParsedPlaylist parsed = readPlaylistFile(u8(pl));
    assert(parsed.refusal.empty() && parsed.entries.size() == 7);
    std::vector<std::string> asked;
    const ResolvedPlaylist r = resolveOnDisk(pl, parsed, {u8(tree / "a.mp3")}, tree, &asked);
    for (const std::string &p : asked) {
        assert(p.rfind("//", 0) != 0 && p.rfind("\\\\", 0) != 0 && "a network path was asked about");
        assert(p.find("server") == std::string::npos);
    }
    assert(r.entries[6].match == EntryMatch::Exact);
    for (std::size_t i = 1; i < 6; ++i) {
        assert(!entryIsOrdinary(r.entries[i].match));
    }
    assert(r.members().size() == 1);
    // /etc/passwd may be asked about by name (stat), and is then only marked.
    assert(!entryIsOrdinary(r.entries[0].match));
    // The facts themselves: a network path answers no, with no question to the disk.
    asked.clear();
    auto facts = diskResolveFacts({}, {}, lower, [&](const std::string &p) { asked.push_back(p); });
    assert(!facts.exists("//server/share/x.mp3"));
    assert(!facts.exists("\\\\server\\share\\x.mp3"));
    assert(facts.canonical("//server/share/x.mp3").empty());
    assert(facts.sizeOf("//server/share/x.mp3") == 0);
    assert(asked.empty());
    // A folder is no file.
    assert(!facts.exists(u8(tree)));
    assert(facts.exists(u8(tree / "a.mp3")));
    assert(facts.sizeOf(u8(tree / "a.mp3")) == 1);
    std::cout << "case 6 (nothing else read, network never asked) OK\n";
}

std::string xspfRaw(const std::string &encodingDecl, const std::string &body)
{
    return "<?xml version=\"1.0\" encoding=\"" + encodingDecl + "\"?>\n<playlist version=\"1\"><trackList>" + body + "</trackList></playlist>\n";
}

// Case 7: the built-in entities, a numeric one, CDATA, declared encodings.
void testXmlText()
{
    ParsedPlaylist p = parseXspf(xspf("", {"/a&amp;b&lt;c&gt;d&quot;e&apos;f&#233;.mp3"}));
    assert(p.refusal.empty() && p.entries.size() == 1);
    assert(p.entries[0].location == "/a&b<c>d\"e'f\xC3\xA9.mp3");
    p = parseXspf(xspf("T &amp; U &#233;", {"/a.mp3"}));
    assert(p.refusal.empty() && p.titleTag == "T & U \xC3\xA9");
    // CDATA: in a location and in titles; its content is taken as written.
    p = parseXspf(xspfRaw("UTF-8", "<track><location><![CDATA[/a&b<c>.mp3]]></location><title><![CDATA[x & <y>]]></title></track>"));
    assert(p.refusal.empty() && p.entries.size() == 1);
    assert(p.entries[0].location == "/a&b<c>.mp3" && p.entries[0].displayTitle == "x & <y>");
    // A declared encoding other than UTF-8 is honoured.
    p = parseXspf(xspfRaw("ISO-8859-1", "<track><location>/caf\xE9.mp3</location></track>"));
    assert(p.refusal.empty() && p.entries.size() == 1);
    assert(p.entries[0].location == "/caf\xC3\xA9.mp3");
    // An unknown one is refused with a sentence, never guessed at.
    p = parseXspf(xspfRaw("x-no-such-charset", "<track><location>/a.mp3</location></track>"));
    assert(!p.refusal.empty() && p.entries.empty());
    // A track without a location is counted, not an entry.
    p = parseXspf(xspfRaw("UTF-8", "<track><title>a</title></track><track><location>/a.mp3</location></track><track/><track><location></location></track>"));
    assert(p.refusal.empty() && p.entries.size() == 1 && p.entriesWithoutFile == 3);
    std::cout << "case 7 (xml text, cdata, encodings, tracks without a file) OK\n";
}

// Case 8: odd locations: an escaped UNC stays network; bare device names.
void testOddEntries(const fs::path &root)
{
    const fs::path tree = root / "tree8";
    writeFile(tree / "a.mp3");
    const fs::path pl = tree / "odd.xspf";
    writeFile(pl, xspf("", {"%5C%5Cserver%5Cshare%5Cx.mp3", "%2F%2Fserver%2Fshare%2Fy.mp3", "CON", "NUL", "a.mp3"}));
    const ParsedPlaylist parsed = readPlaylistFile(u8(pl));
    assert(parsed.refusal.empty() && parsed.entries.size() == 5);
    assert(parsed.entries[0].location == "\\\\server\\share\\x.mp3");
    std::vector<std::string> asked;
    const ResolvedPlaylist r = resolveOnDisk(pl, parsed, {u8(tree / "a.mp3")}, tree, &asked);
    for (const std::string &q : asked) {
        assert(q.find("server") == std::string::npos && "an escaped network path was asked about");
    }
    assert(!entryIsOrdinary(r.entries[0].match) && !entryIsOrdinary(r.entries[1].match));
    assert(r.entries[2].match == EntryMatch::Missing && r.entries[3].match == EntryMatch::Missing);
    assert(r.entries[4].match == EntryMatch::Exact);
    assert(r.members().size() == 1);
    // The same two names in an m3u.
    writeFile(tree / "odd.m3u", "CON\nNUL\nnul.mp3\n");
    const ParsedPlaylist m = readPlaylistFile(u8(tree / "odd.m3u"));
    assert(m.refusal.empty() && m.entries.size() == 3);
    const ResolvedPlaylist rm = resolveOnDisk(tree / "odd.m3u", m, {u8(tree / "a.mp3")}, tree);
    for (const auto &e : rm.entries) {
        assert(e.match == EntryMatch::Missing);
    }
    std::cout << "case 8 (escaped network path, CON and NUL) OK\n";
}

// Case 9: sizes at the edge: a file of exactly 16 MiB, one that grows past it,
// a line of exactly the cap (in bytes), the title cap.
void testEdges(const fs::path &root)
{
    fs::create_directories(root);
    const fs::path exact = root / "exact.xspf";
    {
        std::string text = xspf("", {"/a.mp3"});
        text += std::string(MaxPlaylistFileBytes - text.size(), ' ');
        writeFile(exact, text);
    }
    assert(fs::file_size(exact) == MaxPlaylistFileBytes);
    ParsedPlaylist p = readPlaylistFile(u8(exact));
    assert(p.refusal.empty() && p.entries.size() == 1);
    // It grows past the cap while it is read.
    p = readPlaylistFile(u8(exact), [&] {
        std::ofstream out(exact, std::ios::binary | std::ios::app);
        out << ' ';
    });
    assert(!p.refusal.empty() && p.entries.empty());
    fs::remove(exact);
    const fs::path exactM3u = root / "exact.m3u";
    writeFile(exactM3u, "/a.mp3\n" + std::string(MaxPlaylistFileBytes - 7, '\n'));
    assert(fs::file_size(exactM3u) == MaxPlaylistFileBytes);
    p = readPlaylistFile(u8(exactM3u));
    assert(p.refusal.empty() && p.entries.size() == 1);
    p = readPlaylistFile(u8(exactM3u), [&] {
        std::ofstream out(exactM3u, std::ios::binary | std::ios::app);
        out << '\n';
    });
    assert(!p.refusal.empty() && p.entries.empty());
    fs::remove(exactM3u);

    // A line of exactly 32,768 characters is fine, one more is refused.
    const std::string atCap = "/" + std::string(MaxPlaylistLineBytes - 1, 'a');
    assert(atCap.size() == MaxPlaylistLineBytes);
    p = parseM3u(atCap + "\n", PlaylistFormat::M3u);
    assert(p.refusal.empty() && p.entries.size() == 1);
    p = parseM3u(atCap + "a\n", PlaylistFormat::M3u);
    assert(!p.refusal.empty());
    p = parseXspf(xspf("", {atCap}));
    assert(p.refusal.empty() && p.entries.size() == 1);
    p = parseXspf(xspf("", {atCap + "a"}));
    assert(!p.refusal.empty());
    // The cap counts bytes, as the m3u reader does: 16,384 two-byte letters fit, one more does not.
    const std::string twoByte = "\xC3\xA9";
    std::string wide;
    for (std::size_t i = 0; i < MaxPlaylistLineBytes / 2; ++i) {
        wide += twoByte;
    }
    p = parseXspf(xspf("", {wide}));
    assert(p.refusal.empty() && p.entries.size() == 1);
    p = parseXspf(xspf("", {wide + twoByte}));
    assert(!p.refusal.empty());
    // The title cap: the playlist title and a track title, at the cap and one over.
    const std::string titleAt(MaxPlaylistLineBytes, 't');
    p = parseXspf(xspf(titleAt, {"/a.mp3"}));
    assert(p.refusal.empty() && p.titleTag == titleAt);
    p = parseXspf(xspf(titleAt + "t", {"/a.mp3"}));
    assert(!p.refusal.empty());
    p = parseXspf(xspfRaw("UTF-8", "<track><location>/a.mp3</location><title>" + titleAt + "</title></track>"));
    assert(p.refusal.empty() && p.entries.size() == 1 && p.entries[0].displayTitle == titleAt);
    p = parseXspf(xspfRaw("UTF-8", "<track><location>/a.mp3</location><title>" + titleAt + "t</title></track>"));
    assert(!p.refusal.empty());
    std::cout << "case 9 (16 MiB, 32,768 line, title cap) OK\n";
}

// Case 10: a missing folder is asked once, not once per entry in it.
void testFolderAskedOnce(const fs::path &root)
{
    const fs::path tree = root / "tree10";
    writeFile(tree / "here" / "a.mp3");
    std::vector<std::string> locations;
    for (int i = 0; i < 1000; ++i) {
        locations.push_back("gone/song" + std::to_string(i) + ".mp3");
    }
    locations.push_back("here/a.mp3");
    locations.push_back("here/b.mp3");
    const fs::path pl = tree / "many.xspf";
    writeFile(pl, xspf("", locations));
    const ParsedPlaylist parsed = readPlaylistFile(u8(pl));
    assert(parsed.refusal.empty() && parsed.entries.size() == 1002);
    std::vector<std::string> asked;
    const ResolvedPlaylist r = resolveOnDisk(pl, parsed, {u8(tree / "here" / "a.mp3")}, tree, &asked);
    const std::string gone = u8(tree / "gone");
    std::size_t aboutGone = 0;
    for (const std::string &q : asked) {
        if (q.rfind(gone, 0) == 0) {
            ++aboutGone;
        }
    }
    assert(aboutGone == 1 && "the missing folder was asked about more than once");
    assert(r.entries[1000].match == EntryMatch::Exact);
    assert(r.entries[0].match == EntryMatch::Missing && r.entries[999].match == EntryMatch::Missing);
    assert(r.entries[1001].match == EntryMatch::Missing);
    assert(r.members().size() == 1);
    // The facts directly: one question for a folder, whichever of the three is asked.
    asked.clear();
    auto facts = diskResolveFacts({}, {}, lower, [&](const std::string &q) { asked.push_back(q); });
    for (int i = 0; i < 1000; ++i) {
        const std::string f = gone + "/f" + std::to_string(i) + ".mp3";
        assert(!facts.exists(f) && facts.canonical(f).empty() && facts.sizeOf(f) == 0);
    }
    assert(asked.size() == 1 && asked[0] == gone);
    std::cout << "case 10 (a missing folder is asked once) OK\n";
}

#ifndef _WIN32
// On Linux and Mac a backslash is part of a name, not a folder separator.
void testBackslashInName(const fs::path &root)
{
    const std::string name = "a\\b.mp3";
    writeFile(root / name);
    auto facts = diskResolveFacts({}, {}, lower, nullptr);
    const std::string p = u8(root) + "/" + name;
    assert(facts.exists(p) && "a file with a backslash in its name was called missing");
    assert(!facts.canonical(p).empty() && facts.sizeOf(p) == 1);
    std::cout << "case 11 (backslash in a name) OK\n";
}
#endif

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "playlist_file_reader_test";
    fs::remove_all(root);
    fs::create_directories(root);
    testXspfBasics(root / "c1");
    testXspfNoEntities(root / "c2");
    testCaps(root / "c3");
    testChanging(root / "c4");
    testLinks(root / "c5");
    testNeverElsewhere(root / "c6");
    testXmlText();
    testOddEntries(root / "c8");
    testEdges(root / "c9");
    testFolderAskedOnce(root / "c10");
#ifndef _WIN32
    testBackslashInName(root / "c11");
#endif
    fs::remove_all(root);
    std::cout << "playlist_file_reader_test: all passed\n";
    return 0;
}
