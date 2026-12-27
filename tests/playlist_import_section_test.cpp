// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Tests for the playlist section of a Track Import (#461 S3). Pure: the
// playlists are parsed and resolved in memory with the real resolver and
// the real normalizedPathKey, and the import plan's answer is a fake map.

#include "application/path_key.hpp"
#include "domain/playlist_file.hpp"
#include "gui/edit/playlist_import_section.hpp"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace seabass::domain;
using seabass::gui::FoundPlaylist;
using seabass::gui::PlaylistImportSection;
using seabass::gui::StickClashAnswer;
using seabass::gui::StickPlaylistNode;

namespace
{

std::string key(const std::string &p)
{
    return seabass::application::normalizedPathKey(p);
}

ResolveFacts facts(std::vector<std::string> candidates)
{
    ResolveFacts f;
    f.candidates = std::move(candidates);
    f.pathKey = key;
    f.exists = [](const std::string &p) { return p == "/elsewhere/z.mp3" || p == "/elsewhere/y.mp3"; };
    f.sizeOf = [](const std::string &) { return std::uint64_t(1000); };
    return f;
}

FoundPlaylist found(const std::string &file, std::vector<std::string> locations, const ResolveFacts &f)
{
    FoundPlaylist fp;
    fp.parsed.format = PlaylistFormat::M3u8;
    int n = 1;
    for (auto &l : locations) {
        PlaylistEntryText e;
        e.location = std::move(l);
        e.displayTitle = "title " + std::to_string(n);
        e.line = n++;
        fp.parsed.entries.push_back(std::move(e));
    }
    fp.resolved = resolvePlaylist(file, fp.parsed, f);
    return fp;
}

FoundPlaylist refused(const std::string &file, const ResolveFacts &f)
{
    FoundPlaylist fp;
    fp.parsed.refusal = "This playlist file is too large.";
    fp.resolved = resolvePlaylist(file, fp.parsed, f);
    return fp;
}

PlaylistImportSection section(std::vector<FoundPlaylist> lists, std::vector<StickPlaylistNode> stick = {})
{
    return PlaylistImportSection(std::move(lists), std::move(stick), key);
}

// The plan imports every file it is asked about.
void importAll(PlaylistImportSection &s)
{
    s.takePlanAnswers([](const std::string &) {
        ImportPlanEntry e;
        e.verdict = ImportVerdict::Import;
        return std::optional<ImportPlanEntry>(e);
    });
}

// The plan imports every file, and the stick's playlists hold nothing:
// both facts given, so ready() can be true.
void giveFacts(PlaylistImportSection &s)
{
    importAll(s);
    s.takeStickPlaylistContents({});
}

// Every playlist at the top level under its file's name; the shallowest
// file keeps the plain name, a later file of that name gets a number by
// itself. All ticked, none asks.
void testNamesAndOrder()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/a/b/Mix.pls", {"../../a.mp3"}, f));
    lists.push_back(found("/imp/sub/Mix.m3u", {"../a.mp3"}, f));
    lists.push_back(found("/imp/Other.m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/Mix.m3u8", {"a.mp3"}, f));
    lists.push_back(found("/imp/Friday; Set.m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/mix.m3u", {"a.mp3"}, f));
    auto s = section(std::move(lists), {{"Something else", false}});
    giveFacts(s);
    const auto &r = s.rows();
    assert(r.size() == 6);
    const std::vector<std::pair<std::string, std::string>> want = {
        {"/imp/Friday; Set.m3u", "Friday, Set"},
        // A name in other capitals is another name, as the stick's
        // playlist editing has it.
        {"/imp/mix.m3u", "mix"},
        {"/imp/Mix.m3u8", "Mix"},
        {"/imp/Other.m3u", "Other"},
        {"/imp/sub/Mix.m3u", "Mix (2)"},
        {"/imp/a/b/Mix.pls", "Mix (3)"},
    };
    for (std::size_t i = 0; i < want.size(); ++i) {
        assert(r[i].file == want[i].first);
        assert(r[i].name == want[i].second && r[i].wantedName == want[i].second);
        assert(r[i].ticked);
        assert(r[i].refusal.empty());
        assert(r[i].stickName.empty() && r[i].secondName.empty());
    }
    const auto c = s.counts();
    assert(c.playlists == 6 && c.playlistsTicked == 6 && c.playlistsRefused == 0);
    assert(c.clashes == 0 && s.ready());
}

// Two files whose paths differ only in capitals: ordered by the path as
// spelled, never by the order the disk lists them.
void testCapitalsOrder()
{
    const auto f = facts({"/imp/a.mp3"});
    for (const bool upperFirst : {true, false}) {
        std::vector<FoundPlaylist> lists;
        lists.push_back(found(upperFirst ? "/imp/SET.m3u" : "/imp/set.m3u", {"a.mp3"}, f));
        lists.push_back(found(upperFirst ? "/imp/set.m3u" : "/imp/SET.m3u", {"a.mp3"}, f));
        const auto s = section(std::move(lists));
        assert(s.rows()[0].file == "/imp/SET.m3u" && s.rows()[1].file == "/imp/set.m3u");
    }
}

// A blank or dots-only file name gives "Playlist", never an empty name.
void testBlankAndAccentedNames()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/ .m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/...m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/Caf\xc3\xa9.m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/x/Cafe.m3u", {"../a.mp3"}, f));
    auto s = section(std::move(lists), {{"Playlist", false}, {"Cafe\xcc\x81", false}});
    std::map<std::string, const seabass::gui::PlaylistImportRow *> byFile;
    for (const auto &r : s.rows()) {
        assert(!r.wantedName.empty());
        byFile[r.file] = &r;
    }
    const auto *blank = byFile.at("/imp/ .m3u");
    const auto *dots = byFile.at("/imp/...m3u");
    assert(blank->wantedName == "Playlist" && dots->wantedName == "Playlist (2)");
    // "Playlist" is on the stick: that row asks, the other does not.
    assert(blank->stickName == "Playlist" && dots->stickName.empty());
    assert(blank->secondName == "Playlist (3)");
    // The decomposed spelling on the stick is the same name with its
    // accent stored another way (#512): it asks, by the stick's spelling.
    // "Cafe" is another name.
    const auto *accented = byFile.at("/imp/Caf\xc3\xa9.m3u");
    assert(accented->wantedName == "Caf\xc3\xa9" && accented->stickName == "Cafe\xcc\x81" && accented->name.empty());
    assert(byFile.at("/imp/x/Cafe.m3u")->wantedName == "Cafe");
    // The same spelling on the stick clashes.
    std::vector<FoundPlaylist> again;
    again.push_back(found("/imp/Caf\xc3\xa9.m3u", {"a.mp3"}, f));
    const auto t = section(std::move(again), {{"Caf\xc3\xa9", false}});
    assert(t.rows()[0].stickName == "Caf\xc3\xa9" && t.rows()[0].secondName == "Caf\xc3\xa9 (2)" && !t.ready());
    // Spaces at the ends of the file's name go, as Browse's New Playlist
    // drops them: "  Set .m3u" is the stick's "Set", asked about.
    std::vector<FoundPlaylist> spaced;
    spaced.push_back(found("/imp/  Set .m3u", {"a.mp3"}, f));
    const auto u = section(std::move(spaced), {{"Set", false}});
    assert(u.rows()[0].wantedName == "Set" && u.rows()[0].stickName == "Set");
}

// Names that look the same (#512): the stick's "Café" stored decomposed
// is the folder's "Café", asked about, added to by the stick's own
// spelling; a second name skips the stick's numbered one stored
// decomposed too. A name differing only in capitals is another playlist,
// made beside it.
void testLookAlikeNames()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Caf\xc3\xa9.m3u", {"a.mp3"}, f));
    auto s = section(std::move(lists), {{"Cafe\xcc\x81", false}, {"Cafe\xcc\x81 (2)", false}});
    giveFacts(s);
    const auto &r = s.rows()[0];
    assert(r.stickName == "Cafe\xcc\x81" && r.answer == StickClashAnswer::Ask && r.name.empty() && !s.ready());
    assert(r.secondName == "Caf\xc3\xa9 (3)");
    assert(s.setStickAnswer(0, StickClashAnswer::AddMissing) && s.rows()[0].name == "Cafe\xcc\x81");
    const auto written = s.playlistsToWrite();
    assert(written.size() == 1 && written[0].name == "Cafe\xcc\x81" && written[0].addToStick);
    assert(s.setStickAnswer(0, StickClashAnswer::NewName) && s.rows()[0].name == "Caf\xc3\xa9 (3)");

    std::vector<FoundPlaylist> capitals;
    capitals.push_back(found("/imp/house.m3u", {"a.mp3"}, f));
    auto t = section(std::move(capitals), {{"House", false}});
    giveFacts(t);
    assert(t.rows()[0].stickName.empty() && t.rows()[0].name == "house" && t.ready());
}

// Members in order, each file once; outside ones unticked and marked;
// the rest are problems with their reason.
void testMembersAndProblems()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/list.m3u8",
                          {"a.mp3", "/elsewhere/z.mp3", "nope.mp3", "http://radio.example/s", "b.mp3", "a.mp3", "inner.m3u"}, f));
    auto s = section(std::move(lists));
    const auto &row = s.rows().at(0);
    assert(row.members.size() == 3);
    assert(row.members[0].path == "/imp/a.mp3" && row.members[0].ticked && !row.members[0].outsideFolder);
    assert(!row.members[0].needsCheck && row.members[0].match == EntryMatch::Exact);
    assert(row.members[0].displayTitle == "title 1");
    assert(row.members[1].path == "/elsewhere/z.mp3" && !row.members[1].ticked);
    assert(row.members[1].outsideFolder && row.members[1].needsCheck);
    assert(row.members[2].path == "/imp/b.mp3" && row.members[2].ticked);
    for (const auto &m : row.members) {
        assert(!m.plan);
    }
    assert(row.problems.size() == 3);
    assert(row.problems[0].match == EntryMatch::Missing && row.problems[0].entry.location == "nope.mp3");
    assert(row.problems[1].match == EntryMatch::Stream && row.problems[1].entry.line == 4);
    assert(row.problems[2].match == EntryMatch::NestedPlaylist);
    assert(row.duplicates == 1);

    // The ordinary members are exactly the resolver's members().
    const std::vector<std::string> offered = {"/imp/a.mp3", "/imp/b.mp3"};
    assert(s.offeredPaths() == offered);

    // No plan answer yet: nothing is counted in.
    assert(s.counts().entries == 0 && s.counts().tracks == 0 && s.counts().tracksUnanswered == 2);
    importAll(s);
    const auto c = s.counts();
    assert(c.entries == 2 && c.tracks == 2 && c.tracksUnanswered == 0 && c.tracksNotImported == 0);
    assert(c.tracksUnticked == 0);
    // The outside file is offered in the box, but marked only once ticked.
    assert(c.outsideFolder == 1 && c.outsideTicked == 0 && c.needsCheck == 0);
    assert(c.missing == 1 && c.streams == 1 && c.nested == 1 && c.duplicates == 1 && c.unsure == 0);
}

// Two files that fold to one key: the entry is Unsure, a problem with
// the candidates. A rebased or linked file of the import is ticked but
// marked, like the resolver's checkMembers().
void testUnsureAndChecked()
{
    const auto f = facts({"/imp/Song.mp3", "/imp/SONG.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/l.m3u", {"song.mp3"}, f));
    FoundPlaylist manual;
    manual.resolved.playlistFile = "/imp/m.m3u";
    manual.resolved.name = "m";
    ResolvedEntry rebased;
    rebased.entry.location = "/old/Song.mp3";
    rebased.match = EntryMatch::Rebased;
    rebased.sourceFile = "/imp/Song.mp3";
    ResolvedEntry linked;
    linked.entry.location = "/home/me/link/SONG.mp3";
    linked.match = EntryMatch::ViaLink;
    linked.sourceFile = "/imp/SONG.mp3";
    manual.resolved.entries = {rebased, linked};
    lists.push_back(manual);
    auto s = section(std::move(lists));
    importAll(s);
    const auto &r = s.rows();
    assert(r[0].members.empty() && r[0].problems.size() == 1);
    assert(r[0].problems[0].match == EntryMatch::Unsure && r[0].problems[0].unsureOf.size() == 2);
    assert(r[1].members.size() == 2);
    for (const auto &m : r[1].members) {
        assert(m.ticked && m.needsCheck && !m.outsideFolder);
    }
    assert(s.offeredPaths() == manual.resolved.checkMembers());
    const auto c = s.counts();
    // A row without a member is "no tracks found": unticked, so its
    // unsure entry is not in the totals, only in its own counts.
    assert(c.unsure == 0 && s.countsOf(0).unsure == 1 && c.playlistsNoTracks == 1);
    assert(c.needsCheck == 2 && c.outsideFolder == 0 && c.tracks == 2);
}

// A refused file is listed, unticked for good, and takes no name.
void testRefused()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(refused("/imp/Set.m3u", f));
    lists.push_back(found("/imp/x/Set.m3u", {"../a.mp3"}, f));
    auto s = section(std::move(lists));
    importAll(s);
    const auto &r = s.rows();
    assert(r[0].file == "/imp/Set.m3u" && !r[0].ticked && !r[0].refusal.empty());
    assert(r[1].name == "Set");
    assert(!s.setPlaylistTicked(0, true));
    assert(!s.rows()[0].ticked);
    const auto c = s.counts();
    assert(c.playlists == 2 && c.playlistsTicked == 1 && c.playlistsRefused == 1);
    assert(c.tracks == 1);
}

// Ticks: a file stays offered while any ticked playlist ticks it.
void testTicks()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3", "/imp/c.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/1.m3u", {"b.mp3", "a.mp3", "/elsewhere/z.mp3"}, f));
    lists.push_back(found("/imp/2.m3u", {"c.mp3", "a.mp3", "/elsewhere/z.mp3"}, f));
    auto s = section(std::move(lists));
    importAll(s);
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/b.mp3", "/imp/a.mp3", "/imp/c.mp3"}));
    // One z.mp3 in two playlists is one file outside.
    assert(s.counts().entries == 4 && s.counts().tracks == 3 && s.counts().outsideFolder == 1);
    const auto before = s.counts();

    assert(s.setMemberTicked(0, 2, true));
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/b.mp3", "/imp/a.mp3", "/elsewhere/z.mp3", "/imp/c.mp3"}));
    assert(s.counts().outsideTicked == 1 && s.counts().entries == 5);

    assert(s.setPlaylistTicked(0, false));
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/c.mp3", "/imp/a.mp3"}));
    const auto c = s.counts();
    assert(c.playlistsTicked == 1 && c.entries == 2 && c.tracks == 2 && c.outsideFolder == 1 && c.outsideTicked == 0);
    // The unticked playlist's own counts, for its row.
    const auto own = s.countsOf(0);
    assert(own.playlistsTicked == 0 && own.entries == 3 && own.tracks == 3 && own.outsideTicked == 1);

    assert(!s.setPlaylistTicked(2, true));
    assert(!s.setMemberTicked(1, 3, true));
    assert(!s.setMemberTicked(5, 0, true));
    // Unticking a playlist keeps its member ticks for when it comes back.
    assert(s.setPlaylistTicked(0, true));
    assert(s.rows()[0].members[2].ticked);
    assert(s.counts().entries == 5 && s.counts().tracks == 4 && s.counts().outsideTicked == 1);
    // Back as it was: the same counts.
    assert(s.setMemberTicked(0, 2, false));
    const auto after = s.counts();
    assert(after.entries == before.entries && after.tracks == before.tracks);
    assert(after.outsideFolder == before.outsideFolder && after.outsideTicked == before.outsideTicked);
    assert(after.tracksUnticked == before.tracksUnticked && after.needsCheck == before.needsCheck);
    // a.mp3 unticked in one playlist is still in through the other; b.mp3
    // unticked in its only one is left out by the person.
    assert(s.setMemberTicked(0, 1, false) && s.setMemberTicked(0, 0, false));
    const auto c2 = s.counts();
    assert(c2.tracks == 2 && c2.entries == 2 && c2.tracksUnticked == 1);
    assert(s.countsOf(0).tracksUnticked == 2 && s.countsOf(0).entries == 0);
    // z.mp3 unticked in the first playlist, ticked in the second: in, and
    // marked, once.
    assert(s.setMemberTicked(1, 2, true));
    const auto c3 = s.counts();
    assert(c3.outsideTicked == 1 && c3.needsCheck == 1 && c3.tracks == 3 && c3.tracksUnticked == 1);
    assert(s.countsOf(0).needsCheck == 0 && s.countsOf(1).needsCheck == 1);
}

// One outside file twice in one playlist, and one file spelled two ways
// across playlists: each is one file.
void testOneFileTwice()
{
    const auto f = facts({"/imp/Song.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/1.m3u", {"/elsewhere/z.mp3", "Song.mp3", "/elsewhere/z.mp3"}, f));
    lists.push_back(found("/imp/2.m3u", {"SONG.MP3", "/elsewhere/z.mp3"}, f));
    auto s = section(std::move(lists));
    importAll(s);
    const auto &r = s.rows();
    assert(r[0].members.size() == 2 && r[0].duplicates == 1);
    assert(r[1].members.size() == 2 && r[1].members[0].path == "/imp/Song.mp3");
    assert(r[1].members[0].match == EntryMatch::Folded);
    const auto c = s.counts();
    assert(c.outsideFolder == 1 && c.needsCheck == 0 && c.duplicates == 1);
    assert(c.tracks == 1 && c.entries == 2);
    assert(s.offeredPaths() == std::vector<std::string>{"/imp/Song.mp3"});
}

// A file name stored decomposed (FAT or exFAT on a Mac, an old Mac's
// disk) gives the composed name: it clashes with the stick's "Café", and
// the libraries get the composed bytes.
void testDecomposedFileName()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Cafe\xcc\x81.m3u", {"a.mp3"}, f));
    auto s = section(std::move(lists), {{"Caf\xc3\xa9", false}});
    const auto &r = s.rows()[0];
    assert(r.wantedName == "Caf\xc3\xa9");
    assert(r.stickName == "Caf\xc3\xa9" && r.answer == StickClashAnswer::Ask && r.name.empty());
    assert(r.secondName == "Caf\xc3\xa9 (2)");
    assert(!s.ready());
    assert(s.setStickAnswer(0, StickClashAnswer::AddMissing) && s.rows()[0].name == "Caf\xc3\xa9");
}

// What the plan does not take is counted apart, never as in.
void testPlanCounts()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3", "/imp/c.mp3", "/imp/d.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/1.m3u", {"a.mp3", "b.mp3", "c.mp3", "d.mp3"}, f));
    auto s = section(std::move(lists));
    std::map<std::string, ImportVerdict> verdicts = {{"/imp/a.mp3", ImportVerdict::Import},
                                                     {"/imp/b.mp3", ImportVerdict::DoesNotFit},
                                                     {"/imp/c.mp3", ImportVerdict::OfferedTwice}};
    s.takePlanAnswers([&](const std::string &p) -> std::optional<ImportPlanEntry> {
        const auto it = verdicts.find(p);
        if (it == verdicts.end()) {
            return std::nullopt;
        }
        ImportPlanEntry e;
        e.verdict = it->second;
        return e;
    });
    auto c = s.counts();
    assert(c.entries == 2 && c.tracks == 2 && c.tracksNotImported == 1 && c.tracksUnanswered == 1);
    for (const auto v : {ImportVerdict::PossibleDuplicate, ImportVerdict::UnsupportedFormat, ImportVerdict::Unreadable,
                         ImportVerdict::TooLargeForFilesystem}) {
        verdicts["/imp/b.mp3"] = v;
        s.takePlanAnswers([&](const std::string &p) -> std::optional<ImportPlanEntry> {
            const auto it = verdicts.find(p);
            if (it == verdicts.end()) {
                return std::nullopt;
            }
            ImportPlanEntry e;
            e.verdict = it->second;
            return e;
        });
        assert(s.counts().tracksNotImported == 1 && s.counts().tracks == 2);
    }
    // Unticked by the person: in none of the three.
    assert(s.setMemberTicked(0, 1, false));
    c = s.counts();
    assert(c.tracksNotImported == 0 && c.tracksUnticked == 1 && c.tracks == 2 && c.tracksUnanswered == 1);
}

// What a ticked playlist writes: its members the plan imports or finds
// on the stick, and a possible duplicate too (imported all the same
// later, it goes in at its place); never one the plan cannot take.
void testPlaylistsToWrite()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3", "/imp/c.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/1.m3u", {"a.mp3", "b.mp3", "c.mp3"}, f));
    auto s = section(std::move(lists));
    const std::map<std::string, ImportVerdict> verdicts = {{"/imp/a.mp3", ImportVerdict::Import},
                                                           {"/imp/b.mp3", ImportVerdict::PossibleDuplicate},
                                                           {"/imp/c.mp3", ImportVerdict::Unreadable}};
    s.takePlanAnswers([&](const std::string &p) -> std::optional<ImportPlanEntry> {
        ImportPlanEntry e;
        e.verdict = verdicts.at(p);
        e.offered.file.filePath = p;
        return e;
    });
    s.takeStickPlaylistContents({});
    assert(s.ready());
    const auto written = s.playlistsToWrite();
    assert(written.size() == 1 && written.front().name == "1" && !written.front().addToStick);
    assert(written.front().sources == std::vector<std::string>({"/imp/a.mp3", "/imp/b.mp3"}));
}

// A name the stick has: the row asks, with no default, and holds ready()
// until it is answered or unticked. The answer gives the name.
void testStickClash()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/sub/Warm up.m3u", {"../b.mp3"}, f));
    lists.push_back(found("/imp/Warm up.m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/Set.m3u", {"a.mp3"}, f));
    auto s = section(std::move(lists), {{"Warm up", false}, {"Warm up (3)", false}, {"Warm Up", false}});
    giveFacts(s);
    const auto &r = s.rows();
    assert(r[0].wantedName == "Set" && r[0].stickName.empty() && r[0].name == "Set");
    assert(r[1].wantedName == "Warm up" && r[1].stickName == "Warm up");
    assert(r[1].answer == StickClashAnswer::Ask && r[1].name.empty() && r[1].ticked);
    // Free of the stick's names and of the other file's "Warm up (2)".
    assert(r[1].secondName == "Warm up (4)");
    assert(r[2].wantedName == "Warm up (2)" && r[2].stickName.empty() && r[2].name == "Warm up (2)");
    assert(!s.ready());
    assert(s.counts().clashes == 1 && s.counts().clashesOpen == 1);

    assert(!s.setStickAnswer(0, StickClashAnswer::AddMissing));
    assert(!s.setStickAnswer(7, StickClashAnswer::AddMissing));
    assert(s.setStickAnswer(1, StickClashAnswer::AddMissing));
    assert(s.ready() && s.rows()[1].name == "Warm up" && s.rows()[1].wantedName == "Warm up");
    assert(s.counts().clashes == 1 && s.counts().clashesOpen == 0);
    assert(s.setStickAnswer(1, StickClashAnswer::NewName));
    assert(s.ready() && s.rows()[1].name == "Warm up (4)" && s.rows()[1].wantedName == "Warm up");
    assert(s.setStickAnswer(1, StickClashAnswer::Ask));
    assert(!s.ready() && s.rows()[1].name.empty());
    // An unticked row asks nothing.
    assert(s.setPlaylistTicked(1, false));
    assert(s.ready() && s.counts().clashes == 0);
}

// Two rows that both clash: the numbers are free of the stick and of each
// other in whichever order the answers come.
void testAnswerOrder()
{
    const auto f = facts({"/imp/a.mp3"});
    const auto build = [&]() {
        std::vector<FoundPlaylist> lists;
        lists.push_back(found("/imp/Mix.m3u", {"a.mp3"}, f));
        lists.push_back(found("/imp/Mix (2).m3u", {"a.mp3"}, f));
        auto s = section(std::move(lists), {{"Mix", false}, {"Mix (2)", false}, {"Mix (4)", false}});
        giveFacts(s);
        return s;
    };
    auto one = build();
    auto two = build();
    assert(one.rows()[0].wantedName == "Mix (2)" && one.rows()[1].wantedName == "Mix");
    assert(one.rows()[0].stickName == "Mix (2)" && one.rows()[1].stickName == "Mix");
    assert(one.setStickAnswer(0, StickClashAnswer::NewName) && one.setStickAnswer(1, StickClashAnswer::NewName));
    assert(two.setStickAnswer(1, StickClashAnswer::NewName) && two.setStickAnswer(0, StickClashAnswer::NewName));
    for (const auto *s : {&one, &two}) {
        assert(s->ready());
        assert(s->rows()[0].name == "Mix (2) (2)");
        assert(s->rows()[1].name == "Mix (3)");
    }
    auto three = build();
    auto four = build();
    assert(three.setStickAnswer(1, StickClashAnswer::AddMissing) && three.setStickAnswer(0, StickClashAnswer::NewName));
    assert(four.setStickAnswer(0, StickClashAnswer::NewName) && four.setStickAnswer(1, StickClashAnswer::AddMissing));
    for (const auto *s : {&three, &four}) {
        assert(s->ready());
        assert(s->rows()[1].name == "Mix" && s->rows()[0].name == "Mix (2) (2)");
    }
}

// A folder of that name takes no tracks: only a second one is offered,
// and the row still asks.
void testFolderClash()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Set.m3u", {"a.mp3"}, f));
    auto s = section(std::move(lists), {{"Set", true}});
    giveFacts(s);
    assert(s.rows()[0].stickName == "Set" && s.rows()[0].stickNodeIsFolder);
    assert(s.rows()[0].answer == StickClashAnswer::Ask && s.rows()[0].secondName == "Set (2)");
    assert(!s.ready());
    assert(!s.setStickAnswer(0, StickClashAnswer::AddMissing));
    assert(!s.ready());
    assert(s.setStickAnswer(0, StickClashAnswer::NewName));
    assert(s.ready() && s.rows()[0].name == "Set (2)");
    // Never already on the stick: a folder holds no tracks of its own here.
    s.takeStickPlaylistContents({{"Set", {}}});
    assert(!s.rows()[0].alreadyOnStick);
}

// Every track of the file in the stick's playlist of that name already:
// nothing to ask, the row is left alone. Not known: it asks.
void testAlreadyOnStick()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Set.m3u", {"a.mp3", "b.mp3"}, f));
    auto s = section(std::move(lists), {{"Set", false}});
    assert(!s.ready() && !s.rows()[0].alreadyOnStick);

    std::map<std::string, ImportPlanEntry> plan;
    plan["/imp/a.mp3"].verdict = ImportVerdict::AlreadyOnStick;
    plan["/imp/a.mp3"].existingPath = "/stick/Contents/a.mp3";
    plan["/imp/b.mp3"].verdict = ImportVerdict::AlreadyOnStick;
    plan["/imp/b.mp3"].existingPath = "/stick/Contents/b.mp3";
    const auto answer = [&](const std::string &p) -> std::optional<ImportPlanEntry> {
        const auto it = plan.find(p);
        return it == plan.end() ? std::nullopt : std::optional<ImportPlanEntry>(it->second);
    };

    // The contents without the plan's answers: still not known.
    s.takeStickPlaylistContents({{"Set", {key("/stick/Contents/a.mp3"), key("/stick/Contents/b.mp3")}}});
    assert(!s.rows()[0].alreadyOnStick && !s.ready());
    // One track missing from the stick's playlist: it asks.
    s.takeStickPlaylistContents({{"Set", {key("/stick/Contents/a.mp3")}}});
    s.takePlanAnswers(answer);
    assert(!s.rows()[0].alreadyOnStick && !s.ready());
    // Another playlist's contents say nothing about this one.
    s.takeStickPlaylistContents({{"Other", {key("/stick/Contents/a.mp3"), key("/stick/Contents/b.mp3")}}});
    assert(!s.rows()[0].alreadyOnStick && !s.ready());
    // Both there, the stick's path in other capitals.
    s.takeStickPlaylistContents({{"Set", {key("/stick/Contents/A.mp3"), key("/stick/Contents/b.mp3")}}});
    const auto &r = s.rows()[0];
    assert(r.alreadyOnStick && !r.ticked && r.name == "Set");
    assert(s.ready() && s.offeredPaths().empty());
    assert(!s.setPlaylistTicked(0, true) && !s.setStickAnswer(0, StickClashAnswer::NewName));
    const auto c = s.counts();
    assert(c.playlistsAlreadyOnStick == 1 && c.playlistsTicked == 0 && c.clashes == 0);

    // A track the plan copies is not on the stick: it asks again, ticked.
    plan["/imp/b.mp3"].verdict = ImportVerdict::Import;
    s.takePlanAnswers(answer);
    assert(!s.rows()[0].alreadyOnStick && s.rows()[0].ticked && !s.ready());

    // The person's own untick is kept through a turn on the stick and back.
    assert(s.setPlaylistTicked(0, false) && s.ready());
    plan["/imp/b.mp3"].verdict = ImportVerdict::AlreadyOnStick;
    s.takePlanAnswers(answer);
    assert(s.rows()[0].alreadyOnStick && !s.rows()[0].ticked);
    plan["/imp/b.mp3"].verdict = ImportVerdict::Import;
    s.takePlanAnswers(answer);
    assert(!s.rows()[0].alreadyOnStick && !s.rows()[0].ticked && s.ready());
}

// Tracks used where they are on the stick (#494): an Import in place,
// at the stick's root + destination, counts as on the stick, so a
// playlist of them that the stick's playlist holds asks nothing.
void testAlreadyOnStickInPlace()
{
    const auto f = facts({"/stick/Music/a.mp3", "/stick/Music/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/stick/Music/Set.m3u", {"a.mp3", "b.mp3"}, f));
    auto s = section(std::move(lists), {{"Set", false}});
    s.takePlanAnswers([](const std::string &p) {
        ImportPlanEntry e;
        e.verdict = ImportVerdict::Import;
        e.inPlace = true;
        e.destination = p.substr(std::string("/stick/").size());
        return std::optional<ImportPlanEntry>(e);
    });
    const std::set<std::string> held = {key("/stick/Music/a.mp3"), key("/stick/Music/b.mp3")};
    // Without the stick's root an in-place track's place is not known.
    s.takeStickPlaylistContents({{"Set", held}});
    assert(!s.rows()[0].alreadyOnStick && !s.ready());
    s.takeStickPlaylistContents({{"Set", held}}, "/stick/");
    assert(s.rows()[0].alreadyOnStick && !s.rows()[0].ticked && s.ready());
    assert(s.counts().playlistsAlreadyOnStick == 1);
    // One of them not in the stick's playlist: it asks.
    s.takeStickPlaylistContents({{"Set", {key("/stick/Music/a.mp3")}}}, "/stick");
    assert(!s.rows()[0].alreadyOnStick && s.rows()[0].ticked && !s.ready());
    // In place but not in the stick's playlist is still a track that goes in.
    assert(s.counts().tracks == 2 && s.counts().entries == 2);
}

// ready() waits for both facts: the plan's answers and the stick's
// playlists, in either order.
void testReadyWaitsForFacts()
{
    const auto f = facts({"/imp/a.mp3"});
    for (const bool planFirst : {true, false}) {
        std::vector<FoundPlaylist> lists;
        lists.push_back(found("/imp/Set.m3u", {"a.mp3"}, f));
        auto s = section(std::move(lists));
        assert(!s.ready());
        if (planFirst) {
            importAll(s);
        } else {
            s.takeStickPlaylistContents({});
        }
        assert(!s.ready());
        if (planFirst) {
            s.takeStickPlaylistContents({});
        } else {
            importAll(s);
        }
        assert(s.ready());
    }
}

// A ticked playlist left with no track to add is not made: it counts as
// one with no tracks found and asks nothing.
void testNothingToAdd()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Set.m3u", {"a.mp3", "b.mp3"}, f));
    auto s = section(std::move(lists), {{"Set", false}});
    std::map<std::string, ImportVerdict> verdicts = {{"/imp/a.mp3", ImportVerdict::DoesNotFit}};
    const auto answer = [&](const std::string &p) -> std::optional<ImportPlanEntry> {
        const auto it = verdicts.find(p);
        if (it == verdicts.end()) {
            return std::nullopt;
        }
        ImportPlanEntry e;
        e.verdict = it->second;
        return e;
    };
    s.takePlanAnswers(answer);
    s.takeStickPlaylistContents({});
    // a.mp3 does not fit, b.mp3 has no answer.
    assert(s.rows()[0].ticked && s.rows()[0].nothingToAdd);
    assert(s.ready());
    auto c = s.counts();
    assert(c.playlistsTicked == 0 && c.playlistsNoTracks == 1 && c.clashes == 0);
    assert(c.tracksNotImported == 1 && c.tracksUnanswered == 1);

    verdicts["/imp/a.mp3"] = ImportVerdict::Import;
    s.takePlanAnswers(answer);
    assert(!s.rows()[0].nothingToAdd && !s.ready());
    c = s.counts();
    assert(c.playlistsTicked == 1 && c.playlistsNoTracks == 0 && c.clashes == 1);

    // Its one track unticked by the person: nothing to add again.
    assert(s.setMemberTicked(0, 0, false));
    assert(s.rows()[0].nothingToAdd && s.ready());
    assert(s.counts().playlistsNoTracks == 1 && s.counts().playlistsTicked == 0);
    assert(s.setMemberTicked(0, 0, true));
    assert(!s.rows()[0].nothingToAdd && !s.ready());
}

// A name numbered only because of a second file of that name in this
// import never takes a number the stick has: it gets the next free one
// and asks nothing.
void testNumberedNameAvoidsStick()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Set.m3u", {"a.mp3"}, f));
    lists.push_back(found("/imp/sub/Set.m3u", {"../a.mp3"}, f));
    auto s = section(std::move(lists), {{"Set (2)", false}});
    giveFacts(s);
    assert(s.rows()[0].wantedName == "Set" && s.rows()[0].stickName.empty());
    assert(s.rows()[1].wantedName == "Set (3)" && s.rows()[1].stickName.empty() && s.rows()[1].name == "Set (3)");
    assert(s.ready());

    std::vector<FoundPlaylist> again;
    again.push_back(found("/imp/Set.m3u", {"a.mp3"}, f));
    again.push_back(found("/imp/sub/Set.m3u", {"../a.mp3"}, f));
    auto t = section(std::move(again), {{"Set", false}, {"Set (2)", false}});
    giveFacts(t);
    assert(t.rows()[0].stickName == "Set" && t.rows()[0].secondName == "Set (4)");
    assert(t.rows()[1].wantedName == "Set (3)" && t.rows()[1].stickName.empty());
}

// A readable file of which no entry is found: "no tracks found", greyed.
void testNoTracks()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Gone.m3u", {"x.mp3", "y.mp3"}, f));
    auto s = section(std::move(lists), {{"Gone", false}});
    giveFacts(s);
    assert(!s.rows()[0].ticked && s.rows()[0].problems.size() == 2);
    assert(!s.setPlaylistTicked(0, true));
    assert(s.ready());
    const auto c = s.counts();
    assert(c.playlistsNoTracks == 1 && c.playlistsTicked == 0 && c.missing == 0);
    assert(s.countsOf(0).missing == 2 && s.countsOf(9).playlists == 0);
}

// Its files are there, but the plan takes none of them (#461 review):
// nothing to import, so it is not ticked and cannot be, until a plan
// takes one.
void testNoPlannedTrack()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/Unplanned.m3u", {"a.mp3", "b.mp3"}, f));
    auto s = section(std::move(lists));
    assert(s.rows()[0].ticked && s.rows()[0].members.size() == 2);
    s.takePlanAnswers([](const std::string &) { return std::optional<ImportPlanEntry>(); });
    s.takeStickPlaylistContents({});
    assert(!s.rows()[0].ticked);
    assert(!s.setPlaylistTicked(0, true));
    importAll(s);
    assert(s.rows()[0].ticked);
}

// The plan's answer comes from outside, asked once per file, kept as given.
void testPlanAnswers()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/1.m3u", {"a.mp3", "b.mp3", "/elsewhere/z.mp3"}, f));
    lists.push_back(found("/imp/2.m3u", {"b.mp3", "a.mp3"}, f));
    auto s = section(std::move(lists));

    std::map<std::string, ImportPlanEntry> plan;
    plan["/imp/a.mp3"].verdict = ImportVerdict::Import;
    plan["/imp/a.mp3"].destination = "Contents/a.mp3";
    plan["/imp/b.mp3"].verdict = ImportVerdict::AlreadyOnStick;
    plan["/imp/b.mp3"].existingPath = "/stick/Contents/b.mp3";
    std::map<std::string, int> asked;
    s.takePlanAnswers([&](const std::string &p) -> std::optional<ImportPlanEntry> {
        ++asked[p];
        const auto it = plan.find(p);
        return it == plan.end() ? std::nullopt : std::optional<ImportPlanEntry>(it->second);
    });
    assert(asked.size() == 3);
    for (const auto &[p, n] : asked) {
        assert(n == 1);
    }
    const auto &r = s.rows();
    assert(r[0].members[0].plan && r[0].members[0].plan->destination == "Contents/a.mp3");
    assert(r[0].members[1].plan && r[0].members[1].plan->verdict == ImportVerdict::AlreadyOnStick);
    assert(r[0].members[1].plan->existingPath == "/stick/Contents/b.mp3");
    assert(!r[0].members[2].plan);
    assert(r[1].members[0].plan && r[1].members[0].plan->existingPath == "/stick/Contents/b.mp3");
    // The answer decides no tick.
    assert(r[0].members[1].ticked && !r[0].members[2].ticked);

    // A second answer replaces the first.
    s.takePlanAnswers([](const std::string &) { return std::optional<ImportPlanEntry>(); });
    assert(!s.rows()[0].members[0].plan);
}

void testNeedsPathKey()
{
    bool threw = false;
    try {
        PlaylistImportSection s({}, {}, {});
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);
    const auto s = section({});
    assert(s.rows().empty() && s.offeredPaths().empty() && s.counts().playlists == 0);
}

void testWithoutFile()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/l.xspf", {"a.mp3"}, f));
    lists[0].parsed.entriesWithoutFile = 2;
    const auto s = section(std::move(lists));
    assert(s.rows()[0].entriesWithoutFile == 2 && s.counts().withoutFile == 2);
}

// The outside box on 5,000 outside members: settled once, not per member.
void testOutsideTickedSettlesOnce()
{
    ResolveFacts f = facts({"/imp/a.mp3"});
    f.exists = [](const std::string &p) { return p.starts_with("/far/"); };
    std::vector<std::string> entries{"a.mp3"};
    for (int i = 0; i < 5000; ++i) {
        entries.push_back("/far/t" + std::to_string(i) + ".mp3");
    }
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/big.m3u8", entries, f));
    auto s = section(std::move(lists));
    giveFacts(s);
    assert(s.counts().outsideFolder == 5000 && s.counts().outsideTicked == 0);
    const std::size_t before = s.settleCount();
    assert(s.setOutsideTicked(true));
    assert(s.settleCount() == before + 1);
    assert(s.counts().outsideTicked == 5000);
    assert(s.setOutsideTicked(false) && s.settleCount() == before + 2 && s.counts().outsideTicked == 0);
    auto none = section({});
    assert(!none.setOutsideTicked(true));
}

}  // namespace

int main(int argc, char **argv)
{
    const std::vector<std::pair<std::string, void (*)()>> all = {
        {"testNamesAndOrder", testNamesAndOrder},
        {"testMembersAndProblems", testMembersAndProblems},
        {"testUnsureAndChecked", testUnsureAndChecked},
        {"testRefused", testRefused},
        {"testTicks", testTicks},
        {"testPlanAnswers", testPlanAnswers},
        {"testCapitalsOrder", testCapitalsOrder},
        {"testBlankAndAccentedNames", testBlankAndAccentedNames},
        {"testOneFileTwice", testOneFileTwice},
        {"testPlanCounts", testPlanCounts},
        {"testPlaylistsToWrite", testPlaylistsToWrite},
        {"testDecomposedFileName", testDecomposedFileName},
        {"testStickClash", testStickClash},
        {"testAnswerOrder", testAnswerOrder},
        {"testFolderClash", testFolderClash},
        {"testAlreadyOnStick", testAlreadyOnStick},
        {"testNoTracks", testNoTracks},
        {"testNoPlannedTrack", testNoPlannedTrack},
        {"testAlreadyOnStickInPlace", testAlreadyOnStickInPlace},
        {"testReadyWaitsForFacts", testReadyWaitsForFacts},
        {"testNothingToAdd", testNothingToAdd},
        {"testNumberedNameAvoidsStick", testNumberedNameAvoidsStick},
        {"testNeedsPathKey", testNeedsPathKey},
        {"testWithoutFile", testWithoutFile},
        {"testOutsideTickedSettlesOnce", testOutsideTickedSettlesOnce},
        {"testLookAlikeNames", testLookAlikeNames},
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
    std::cout << "playlist_import_section_test: all passed\n";
    return 0;
}
