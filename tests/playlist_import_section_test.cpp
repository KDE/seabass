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

PlaylistImportSection section(std::vector<FoundPlaylist> lists, std::set<std::string> taken = {})
{
    return PlaylistImportSection(std::move(lists), std::move(taken), key);
}

// Every playlist at the top level under its file's name; the shallowest
// file keeps the plain name, a clash with the stick or an earlier row gets
// a number. All ticked.
void testNamesAndOrder()
{
    const auto f = facts({});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/a/b/mix.pls", {}, f));
    lists.push_back(found("/imp/sub/Mix.m3u", {}, f));
    lists.push_back(found("/imp/Other.m3u", {}, f));
    lists.push_back(found("/imp/Mix.m3u8", {}, f));
    lists.push_back(found("/imp/Friday; Set.m3u", {}, f));
    const auto s = section(std::move(lists), {key("Other")});
    const auto &r = s.rows();
    assert(r.size() == 5);
    const std::vector<std::pair<std::string, std::string>> want = {
        {"/imp/Friday; Set.m3u", "Friday, Set"},
        {"/imp/Mix.m3u8", "Mix"},
        {"/imp/Other.m3u", "Other (2)"},
        {"/imp/sub/Mix.m3u", "Mix (2)"},
        {"/imp/a/b/mix.pls", "mix (3)"},
    };
    for (std::size_t i = 0; i < want.size(); ++i) {
        assert(r[i].file == want[i].first);
        assert(r[i].name == want[i].second);
        assert(r[i].ticked);
        assert(r[i].refusal.empty());
    }
    const auto c = s.counts();
    assert(c.playlists == 5 && c.playlistsTicked == 5 && c.playlistsRefused == 0);
}

// Members in order, each file once; outside ones unticked and marked;
// the rest are problems with their reason.
void testMembersAndProblems()
{
    const auto f = facts({"/imp/a.mp3", "/imp/b.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(found("/imp/list.m3u8",
                          {"a.mp3", "/elsewhere/z.mp3", "nope.mp3", "http://radio.example/s", "b.mp3", "a.mp3", "inner.m3u"}, f));
    const auto s = section(std::move(lists));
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

    const auto c = s.counts();
    assert(c.entries == 2 && c.tracks == 2);
    assert(c.outsideFolder == 1 && c.outsideTicked == 0 && c.needsCheck == 1);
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
    const auto s = section(std::move(lists));
    const auto &r = s.rows();
    assert(r[0].members.empty() && r[0].problems.size() == 1);
    assert(r[0].problems[0].match == EntryMatch::Unsure && r[0].problems[0].unsureOf.size() == 2);
    assert(r[1].members.size() == 2);
    for (const auto &m : r[1].members) {
        assert(m.ticked && m.needsCheck && !m.outsideFolder);
    }
    assert(s.offeredPaths() == manual.resolved.checkMembers());
    const auto c = s.counts();
    assert(c.unsure == 1 && c.needsCheck == 2 && c.outsideFolder == 0 && c.tracks == 2);
}

// A refused file is listed, unticked for good, and takes no name.
void testRefused()
{
    const auto f = facts({"/imp/a.mp3"});
    std::vector<FoundPlaylist> lists;
    lists.push_back(refused("/imp/Set.m3u", f));
    lists.push_back(found("/imp/x/Set.m3u", {"../a.mp3"}, f));
    auto s = section(std::move(lists));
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
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/b.mp3", "/imp/a.mp3", "/imp/c.mp3"}));
    assert(s.counts().entries == 4 && s.counts().outsideFolder == 2);

    assert(s.setMemberTicked(0, 2, true));
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/b.mp3", "/imp/a.mp3", "/elsewhere/z.mp3", "/imp/c.mp3"}));
    assert(s.counts().outsideTicked == 1 && s.counts().entries == 5);

    assert(s.setPlaylistTicked(0, false));
    assert((s.offeredPaths() == std::vector<std::string>{"/imp/c.mp3", "/imp/a.mp3"}));
    const auto c = s.counts();
    assert(c.playlistsTicked == 1 && c.entries == 2 && c.tracks == 2 && c.outsideFolder == 1 && c.outsideTicked == 0);

    assert(!s.setPlaylistTicked(2, true));
    assert(!s.setMemberTicked(1, 3, true));
    assert(!s.setMemberTicked(5, 0, true));
    // Unticking a playlist keeps its member ticks for when it comes back.
    assert(s.setPlaylistTicked(0, true));
    assert(s.rows()[0].members[2].ticked);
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
        {"testNeedsPathKey", testNeedsPathKey},
        {"testWithoutFile", testWithoutFile},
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
