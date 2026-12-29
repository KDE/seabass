// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// application::summarizeEngineUpdate, the stick card badge's answer for
// Sync after Rekordbox Export, from the page's own plan over hand-built
// Tracks stage rows (no cues read), through the same input builder the
// page and seabass-cli use. Each expected value is pinned by hand from
// the input as written, and where the badge is quiet the plan is checked
// empty too: the badge and the page agree.

#include "application/use_cases/summarize_engine_update.hpp"

#include <cassert>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/engine_update_planning.hpp"

using namespace seabass;
using namespace seabass::domain;
using seabass::application::EngineUpdateNeed;
using seabass::application::engineUpdateNeedName;

namespace
{

const std::string Root = "/media/me/STICK";

std::string relativeOf(const std::string &filePath)
{
    return application::stickRelativePathOf(filePath, Root);
}
std::string keyOf(const std::string &relative)
{
    return application::normalizedPathKey(relative);
}

Track track(const std::string &format, const std::string &id, const std::string &relative,
            std::vector<PlaylistMembership> playlists = {})
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = Root + "/" + relative;
    t.filename = relative.substr(relative.rfind('/') + 1);
    t.title = t.filename;
    t.playlists = std::move(playlists);
    return t;
}

// rekordbox now: two tracks in "Folder/List" (id 7), b before a; c alone.
std::vector<Track> rekordbox()
{
    std::vector<Track> r;
    r.push_back(track("rekordbox", "1", "Contents/a.mp3", {{"Folder/List", 1, 7}}));
    r.push_back(track("rekordbox", "2", "Contents/b.mp3", {{"Folder/List", 0, 7}}));
    r.push_back(track("rekordbox", "3", "Contents/c.mp3"));
    r[0].rating = 3;
    return r;
}

std::vector<PlaylistInfo> tree(const std::string &folder = "Folder")
{
    return {{folder, true, 3}, {folder + "/List", false, 7}};
}

// Engine with the same files, playlist and rating, as a sync leaves it.
std::vector<Track> engine()
{
    std::vector<Track> e;
    e.push_back(track("engine", "11", "Contents/a.mp3", {{"Folder/List", 1, 0}}));
    e.push_back(track("engine", "12", "Contents/b.mp3", {{"Folder/List", 0, 0}}));
    e.push_back(track("engine", "13", "Contents/c.mp3"));
    e[0].rating = 3;
    return e;
}

std::vector<EnginePlaylistInfo> enginePlaylists()
{
    EnginePlaylistInfo folder;
    folder.path = "Folder";
    folder.folder = true;
    folder.hasChildren = true;
    folder.titles = {"Folder"};
    EnginePlaylistInfo list;
    list.path = "Folder/List";
    list.titles = {"Folder", "List"};
    return {folder, list};
}

// The record Seabass would have saved from `r` and `t` at `sequence`.
RekordboxBaseline baselineOf(const std::vector<Track> &r, const std::vector<PlaylistInfo> &t, std::uint64_t sequence)
{
    BaselineGaps gaps;
    RekordboxBaseline b = baselineFrom(r, t, sequence, relativeOf, keyOf, &gaps);
    assert(gaps.unkeyedTracks.empty() && gaps.unknownMemberships.empty() && gaps.orphanPlaylists.empty());
    return b;
}

// The page's plan of the stick, as the badge's request makes it.
EngineUpdateProposal planOf(const std::vector<Track> &r, const std::vector<Track> &e,
                            const std::optional<RekordboxBaseline> &b, std::uint64_t sequence,
                            const std::vector<DeletedTrack> &deleted = {})
{
    application::EngineUpdateStickFacts facts;
    facts.stickRoot = Root;
    facts.rekordboxPlaylists = tree();
    facts.enginePlaylists = enginePlaylists();
    facts.baseline = b;
    facts.currentSequence = sequence;
    facts.deletedTracks = deleted;
    for (const auto &row : e) {
        facts.enginePdbImportKey[row.sourceId] = 1;
    }
    return EngineUpdatePlanner::plan(application::buildEngineUpdateInput(r, e, std::move(facts)));
}

EngineUpdateNeed summarize(const std::vector<Track> &r, const std::vector<Track> &e,
                           const std::optional<RekordboxBaseline> &b, std::uint64_t sequence, std::uint64_t counter)
{
    return application::summarizeEngineUpdate(planOf(r, e, b, sequence), counter);
}

void testNames()
{
    assert(engineUpdateNeedName(EngineUpdateNeed::None).empty());
    assert(engineUpdateNeedName(EngineUpdateNeed::Cues) == "cues");
    assert(engineUpdateNeedName(EngineUpdateNeed::Library) == "library");
    std::cout << "names OK\n";
}

void testLibraryPart()
{
    EngineUpdateProposal p;
    assert(!application::engineUpdateTouchesLibrary(p));
    EngineUpdateConflict cue;
    cue.header.key = cueItemKey("contents/a.mp3", CuePoint{});
    assert(cue.header.key.rfind("cue:", 0) == 0);
    p.conflicts.push_back(cue);
    p.cuesToEngine.emplace_back();
    p.engineOwnKept.emplace_back();
    p.notAdded.emplace_back();
    p.declinedSuppressed.push_back(trackItemKey("contents/a.mp3"));
    assert(!application::engineUpdateTouchesLibrary(p) && "cues, Engine's own, refusals: nothing for the library");
    // A refusal (no side to choose, as for duplicate Engine rows or a path
    // rekordbox spells twice) says what to do elsewhere: not a sync.
    EngineUpdateConflict refusal;
    refusal.header.key = playlistItemKey(14);
    p.conflicts.push_back(refusal);
    assert(!application::engineUpdateTouchesLibrary(p));
    // A beat grid or waveform question (only the page raises them).
    EngineUpdateConflict grid;
    grid.header.key = "analysis:contents/a.mp3";
    grid.rekordboxChoice.emplace_back(MetadataEdit{});
    p.conflicts.push_back(grid);
    assert(!application::engineUpdateTouchesLibrary(p));
    // #368: the one question about genres nothing recorded, left open, is
    // a normal choice: no badge, nothing open for the record. A single
    // track's genre question is the library's.
    EngineUpdateConflict genres;
    genres.header.key = UnrecordedGenresItemKey;
    genres.rekordboxChoice.emplace_back(MetadataEdit{});
    p.conflicts.push_back(genres);
    assert(!application::engineUpdateTouchesLibrary(p) && "the open genre question is nothing to sync");
    {
        EngineUpdateProposal alone;
        alone.conflicts.push_back(genres);
        assert(!application::engineUpdateLeavesOpen(alone) && "nor something the record leaves open");
    }
    {
        EngineUpdateProposal single;
        EngineUpdateConflict genre;
        genre.header.key = genreItemKey("contents/a.mp3");
        genre.rekordboxChoice.emplace_back(MetadataEdit{});
        single.conflicts.push_back(genre);
        assert(application::engineUpdateTouchesLibrary(single) && application::engineUpdateLeavesOpen(single));
    }
    {
        // The first Sync's sentence: what is left undecided is asked again,
        // a genre as anything else (#570).
        EngineUpdateProposal first;
        assert(application::engineUpdateIntroText(first).ends_with("stays as it is and is asked again next time."));
        first.conflicts.push_back(genres);
        const std::string said = application::engineUpdateIntroText(first);
        std::cout << "  " << said << "\n";
        assert(said == application::engineUpdateIntroText(EngineUpdateProposal{}));
    }
    EngineUpdateConflict rating;
    rating.header.key = ratingItemKey("contents/a.mp3");
    rating.rekordboxChoice.emplace_back(MetadataEdit{});
    p.conflicts.push_back(rating);
    assert(application::engineUpdateTouchesLibrary(p));
    std::cout << "library part OK\n";
}

void testWithBaseline()
{
    const auto r = rekordbox();
    const auto b = baselineOf(r, tree(), 500);

    // Level, and rekordbox has not exported since.
    assert(summarize(r, engine(), b, 500, 500) == EngineUpdateNeed::None);
    // Engine's counter plays no part with a record.
    assert(summarize(r, engine(), b, 500, 14) == EngineUpdateNeed::None);
    // The export moved on, nothing in the library did: Seabass's record is
    // behind, which is nothing the user has to do (#451).
    assert(summarize(r, engine(), b, 501, 500) == EngineUpdateNeed::None);

    // A track rekordbox added that Engine lacks: an add on the page.
    {
        auto more = r;
        more.push_back(track("rekordbox", "4", "Contents/d.mp3"));
        assert(summarize(more, engine(), b, 501, 500) == EngineUpdateNeed::Library);
        // Declined at that state: quiet, the page leaves it out too.
        auto declined = b;
        declined.declined[trackItemKey("contents/d.mp3")] = engineUpdateStateHash("track:present:Contents/d.mp3");
        assert(summarize(more, engine(), declined, 501, 500) == EngineUpdateNeed::None);
    }
    // A rating rekordbox changed: an edit on the page.
    {
        auto rated = r;
        rated[1].rating = 5;
        assert(summarize(rated, engine(), b, 501, 500) == EngineUpdateNeed::Library);
    }
    // A track rekordbox removed that Engine still lists.
    {
        auto fewer = r;
        fewer.pop_back();
        assert(summarize(fewer, engine(), b, 501, 500) == EngineUpdateNeed::Library);
    }

    // The stick from the report: the record is behind both libraries. Since
    // it was saved, the folder was renamed ("Old" to "Folder") and c.mp3
    // added, in rekordbox and in Engine alike (an edit Seabass wrote to
    // both, or an import the player did). rekordbox differs from the
    // record, but Engine already has every change, so the page finds
    // nothing; the badge said "library" all the same, and clicking it
    // opened an empty page.
    {
        std::vector<Track> before = r;
        before.pop_back();
        for (auto &row : before) {
            for (auto &membership : row.playlists) {
                membership.name = "Old/List";
            }
        }
        const auto behind = baselineOf(before, tree("Old"), 500);
        assert(behind.findPlaylist(3)->path == "Old" && behind.findTrack("contents/c.mp3") == nullptr);
        const EngineUpdateProposal plan = planOf(r, engine(), behind, 501);
        assert(plan.empty() && "the page finds nothing to sync");
        assert(application::summarizeEngineUpdate(plan, 500) == EngineUpdateNeed::None);
    }
    // A track the DJ deleted, alone or in a playlist, which rekordbox
    // exported again: offered on the page, and no badge that nothing ends.
    // The record still sees it: it must not take the track in.
    for (const bool inPlaylist : {true, false}) {
        const std::size_t at = inPlaylist ? 0 : 2;
        auto e = engine();
        e.erase(e.begin() + static_cast<std::ptrdiff_t>(at));
        // With artist and length, it is that track for sure.
        auto exported = r;
        exported[at].artist = "Artist";
        exported[at].durationSeconds = 200.0;
        // The record as the delete's own save left it.
        auto left = exported;
        left.erase(left.begin() + static_cast<std::ptrdiff_t>(at));
        const auto record = baselineOf(left, tree(), 500);
        const DeletedTrack deleted{"2026-12-25", "Artist", exported[at].title, 200.0, inPlaylist ? "Contents/a.mp3" : "Contents/c.mp3"};
        const EngineUpdateProposal plan = planOf(exported, e, record, 501, {deleted});
        assert(plan.tracksToAdd.size() == 1 && plan.membership.empty() == !inPlaylist);
        assert(application::engineUpdateTouchesLibrary(plan) && !application::engineUpdateWaitsForLibrary(plan));
        assert(application::summarizeEngineUpdate(plan, 500) == EngineUpdateNeed::None);
        // A new track beside it is something to sync.
        auto more = exported;
        more.push_back(track("rekordbox", "4", "Contents/d.mp3"));
        assert(application::summarizeEngineUpdate(planOf(more, e, record, 501, {deleted}), 500) == EngineUpdateNeed::Library);
    }
    // A track the record holds and neither library lists any more: the
    // page has nothing to remove.
    {
        auto gone = b;
        BaselineTrack old;
        old.pathKey = "contents/removed.mp3";
        old.stickRelativePath = "Contents/Removed.mp3";
        gone.tracks.push_back(old);
        const EngineUpdateProposal plan = planOf(r, engine(), gone, 501);
        assert(plan.empty());
        assert(application::summarizeEngineUpdate(plan, 500) == EngineUpdateNeed::None);
    }
    // A cue rekordbox has and Engine lacks is the cue pass's, never the
    // library's: on the Tracks stage the plan's cue items mean nothing.
    {
        auto cued = r;
        CuePoint hot;
        hot.kind = CuePoint::Kind::Hot;
        hot.hotCueNumber = 1;
        hot.positionMs = 1000.0;
        cued[2].cues.push_back(hot);
        assert(summarize(cued, engine(), b, 501, 500) == EngineUpdateNeed::None);
        assert(summarize(cued, engine(), b, 500, 500) == EngineUpdateNeed::None);
    }
    std::cout << "with a baseline OK\n";
}

void testWithoutBaseline()
{
    const auto r = rekordbox();
    const std::optional<RekordboxBaseline> none;

    // Level, and the player would not offer its import.
    assert(summarize(r, engine(), none, 15132, 15132) == EngineUpdateNeed::None);
    // The counter test: the player would offer the import.
    assert(summarize(r, engine(), none, 15132, 14204) == EngineUpdateNeed::Cues);

    // A rekordbox track Engine lacks: an addition, checked on the page.
    {
        auto e = engine();
        e.pop_back();
        assert(summarize(r, e, none, 15132, 15132) == EngineUpdateNeed::Library);
        assert(summarize(r, e, none, 15132, 14204) == EngineUpdateNeed::Library);
    }
    // An Engine streaming row is no stand-in for a rekordbox file.
    {
        auto e = engine();
        e[2].streamingSource = "TIDAL";
        assert(summarize(r, e, none, 15132, 15132) == EngineUpdateNeed::Library);
    }
    std::cout << "without a baseline OK\n";
}

}  // namespace

int main()
{
    testNames();
    testLibraryPart();
    testWithBaseline();
    testWithoutBaseline();
    std::cout << "summarize_engine_update_test OK\n";
    return 0;
}
