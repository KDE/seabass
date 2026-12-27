// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// application::buildEngineUpdateInput, the input seabass-cli
// sync-after-export and the GUI hand EngineUpdatePlanner: how a
// Track::filePath becomes a stick-relative path and a key, that the
// pdbImportKey map and the playlist tree (folders too) reach the planner
// as given, and that fileExists decides between an add and a refusal.
// Every expected value is pinned by hand from the input as written.

#include "application/use_cases/plan_engine_update.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"

using namespace seabass;
using namespace seabass::domain;
using seabass::application::buildEngineUpdateInput;
using seabass::application::EngineUpdateStickFacts;
using seabass::application::stickRelativePathOf;

namespace
{

Track track(const std::string &format, const std::string &id, const std::string &filePath,
            std::vector<PlaylistMembership> playlists = {})
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = filePath;
    t.filename = filePath.substr(filePath.rfind('/') + 1);
    t.title = t.filename;
    t.artist = "Artist";
    t.durationSeconds = 200.0;
    t.fileSizeBytes = 1000;  // present: matchTracks pairs by path alone
    t.playlists = std::move(playlists);
    return t;
}

void testStickRelativePath()
{
    assert(stickRelativePathOf("/media/me/STICK/Contents/A/b.mp3", "/media/me/STICK") == "Contents/A/b.mp3");
    assert(stickRelativePathOf("/media/me/STICK/Contents/A/b.mp3", "/media/me/STICK/") == "Contents/A/b.mp3");
    // An Engine row's path, as the reader joins it: the library folder
    // plus "../Contents/...".
    assert(stickRelativePathOf("/media/me/STICK/Engine Library/../Contents/A/b.mp3", "/media/me/STICK")
           == "Contents/A/b.mp3");
    // Not under the root: no key, rather than the bare filename.
    assert(stickRelativePathOf("/media/me/OTHER/Contents/A/b.mp3", "/media/me/STICK").empty());
    assert(stickRelativePathOf("/media/me/STICK", "/media/me/STICK").empty());
    assert(stickRelativePathOf("", "/media/me/STICK").empty());
    assert(stickRelativePathOf("/media/me/STICK/a.mp3", "").empty());
    // The root compared as spellingBelowStickRoot() compares it (#187):
    // by key, so a stick root handed over in other letters is the stick,
    // and the file keeps its own letters below it.
    assert(stickRelativePathOf("/media/me/STICK/Contents/A/b.mp3", "/media/me/stick") == "Contents/A/b.mp3");
    assert(stickRelativePathOf("/media/me/STICK2/a.mp3", "/media/me/STICK").empty());
#if defined(_WIN32)
    assert(stickRelativePathOf("\\\\?\\D:\\Contents\\a.mp3", "D:\\") == "Contents/a.mp3");
    assert(stickRelativePathOf("d:\\Contents\\a.mp3", "D:") == "Contents/a.mp3");
#endif
}

void testPathFunctionsAndFacts()
{
    EngineUpdateStickFacts facts;
    facts.stickRoot = "/media/me/STICK";
    facts.rekordboxPlaylists = {{"Folder", true, 3}, {"Folder/List", false, 7}};
    facts.enginePlaylists = {{"Own", false, 1}};
    facts.currentSequence = 15132;
    facts.enginePdbImportKey = {{"11", 42}, {"12", 0}};
    const EngineUpdateInput in = buildEngineUpdateInput({}, {}, facts);

    // The key is normalizedPathKey of the stick-relative path: case and
    // the decomposed accent folded, slashes kept.
    const std::string decomposed = "Contents/Ko\xCC\x88lsch/Song.MP3";  // "o" + U+0308
    assert(in.stickRelativeOf("/media/me/STICK/" + decomposed) == decomposed);
    assert(in.pathKeyOf(decomposed) == "contents/k\xC3\xB6lsch/song.mp3");  // U+00F6
    assert(in.stickRelativeOf("/elsewhere/Contents/a.mp3").empty());

    assert(in.currentSequence == 15132);
    assert(!in.baseline);
    assert(in.enginePdbImportKey.size() == 2);
    assert(in.enginePdbImportKey.at("11") == 42);
    assert(in.enginePdbImportKey.at("12") == 0);
    assert(in.rekordboxPlaylists.size() == 2);
    assert(in.rekordboxPlaylists[0].path == "Folder" && in.rekordboxPlaylists[0].folder
           && in.rekordboxPlaylists[0].id == 3);
    assert(in.rekordboxPlaylists[1].path == "Folder/List" && !in.rekordboxPlaylists[1].folder
           && in.rekordboxPlaylists[1].id == 7);
    assert(in.enginePlaylists.size() == 1 && in.enginePlaylists[0].path == "Own");
    assert(!in.fileExists);
}

// The fallback on a hand-built stick, through the planner: what each fact
// changes in the proposal.
void testPlanFromBuiltInput()
{
    const std::string root = "/media/me/STICK";
    std::vector<Track> rekordbox = {
        track("rekordbox", "1", root + "/Contents/A/a.mp3", {{"Folder/List", 1}}),
        track("rekordbox", "2", root + "/Contents/B/b.mp3"),  // file missing
        track("rekordbox", "3", root + "/Contents/E/e.mp3"),  // file present, Engine lacks it
    };
    std::vector<Track> engine = {
        // The same file as rekordbox's 1, in another case: one key.
        track("engine", "10", root + "/Contents/a/A.MP3"),
        track("engine", "11", root + "/Contents/C/c.mp3"),  // imported, rekordbox dropped it
        track("engine", "12", root + "/Contents/D/d.mp3"),  // Engine's own
    };

    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    facts.rekordboxPlaylists = {{"Folder", true, 3}, {"Folder/List", false, 7}};
    facts.currentSequence = 15132;
    facts.enginePdbImportKey = {{"10", 1}, {"11", 2}, {"12", 0}};
    facts.fileExists = [](const std::string &relative) { return relative != "Contents/B/b.mp3"; };

    const EngineUpdateProposal p = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, engine, facts));

    assert(!p.hasBaseline);
    assert(p.currentSequence == 15132);
    // e.mp3: added, checked. b.mp3: refused, the file is not on the stick.
    assert(p.tracksToAdd.size() == 1);
    assert(p.tracksToAdd[0].stickRelativePath == "Contents/E/e.mp3");
    assert(p.tracksToAdd[0].pathKey == "contents/e/e.mp3");
    assert(p.tracksToAdd[0].header.checkedByDefault);
    assert(p.notAdded.size() == 1);
    assert(p.notAdded[0].stickRelativePath == "Contents/B/b.mp3");
    assert(p.notAdded[0].header.reason == EngineUpdateReason::FileNotOnStick);
    // a.mp3 is one file in two spellings: neither added nor removed.
    for (const auto &add : p.tracksToAdd) {
        assert(add.pathKey != "contents/a/a.mp3");
    }
    // c.mp3: pdbImportKey 2, a conflict. d.mp3: pdbImportKey 0, kept.
    int importedConflicts = 0;
    for (const auto &c : p.conflicts) {
        if (c.header.reason == EngineUpdateReason::NoBaselineImportedRow) {
            ++importedConflicts;
            assert(c.pathKey == "contents/c/c.mp3");
        }
    }
    assert(importedConflicts == 1);
    int ownTracks = 0;
    for (const auto &k : p.engineOwnKept) {
        if (k.header.reason == EngineUpdateReason::NoBaselineEngineOnly && k.playlistPath.empty()) {
            ++ownTracks;
            assert(k.engine.sourceId == "12");
        }
    }
    assert(ownTracks == 1);
    assert(p.tracksToRemove.empty());
    // The folder from the tree is created, before the list inside it.
    assert(p.playlistsToCreate.size() == 2);
    assert(p.playlistsToCreate[0].path == "Folder" && p.playlistsToCreate[0].folder);
    assert(p.playlistsToCreate[1].path == "Folder/List" && !p.playlistsToCreate[1].folder);
    // Unset fileExists: every file is taken to be there, and b.mp3 is
    // proposed as an add.
    facts.fileExists = nullptr;
    const EngineUpdateProposal unchecked = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, engine, facts));
    assert(unchecked.tracksToAdd.size() == 2);
    assert(unchecked.notAdded.empty());
}

// #337: two copies of one track on the stick with the same tags (a
// "02_X.mp3" and its "02_X-1.mp3" twin), rekordbox pointing at the second
// in another case and Engine holding a row for each. The pairing takes
// each row's own file's row: the twin is not paired by its tags, so no
// false "Engine lists this file 2 times" and the twin stays Engine's own.
// The paths do not exist, so sameFile says nothing and the key decides,
// as on a stick with case-folding names.
void testTwinCopyPairsWithItsOwnRow()
{
    const std::string root = "/media/me/STICK";
    const auto twin = [](const std::string &format, const std::string &id, const std::string &filePath) {
        Track t = track(format, id, filePath);
        t.title = "Song";
        t.fileSizeBytes = 0;  // unknown size: the tag fallback is open
        return t;
    };
    std::vector<Track> rekordbox = {twin("rekordbox", "r1", root + "/contents/02_x-1.mp3")};
    rekordbox[0].playlists = {{"List", 1}};
    std::vector<Track> engine = {
        twin("engine", "e-twin", root + "/Contents/02_X.mp3"),
        twin("engine", "e-own", root + "/Contents/02_X-1.mp3"),
    };
    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    facts.rekordboxPlaylists = {{"List", false, 7}};
    facts.currentSequence = 3;
    facts.enginePdbImportKey = {{"e-twin", 0}, {"e-own", 1}};

    const EngineUpdateProposal p = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, engine, facts));
    for (const auto &c : p.conflicts) {
        assert(c.header.reason != EngineUpdateReason::DuplicateEngineRows);
    }
    assert(p.tracksToAdd.empty());
    int twinKept = 0;
    for (const auto &k : p.engineOwnKept) {
        if (k.header.reason == EngineUpdateReason::NoBaselineEngineOnly && k.playlistPath.empty()) {
            assert(k.engine.sourceId == "e-twin");
            ++twinKept;
        }
    }
    assert(twinKept == 1);

    // The GUI's own copy of that pairing (the file a membership is
    // written to): the own row, pointing into the caller's vector, and a
    // streaming row left out.
    Track streaming = twin("engine", "e-stream", "");
    streaming.streamingSource = "tidal";
    engine.insert(engine.begin(), streaming);
    const auto pairs = application::engineUpdatePairs(rekordbox, engine);
    assert(pairs.size() == 1);
    assert(pairs[0].first == &rekordbox[0]);
    assert(pairs[0].second == &engine[2]);
    assert(pairs[0].second->sourceId == "e-own");
}

// #361: the stick's "<name> tracks" pairs reach the planner through the
// facts. A paired child is read as its folder's own tracks: one Engine
// playlist "X", never a twin "X/X tracks". Folding twice (the GUI folds
// before it keeps rekordbox's side for the record, then builds the input)
// changes nothing, and a pair whose child is gone reaches the planner.
void testTracksChildrenFold()
{
    const std::string root = "/media/me/STICK";
    const std::vector<Track> rekordbox = {
        track("rekordbox", "1", root + "/Contents/A/a.mp3", {{"X/X tracks", 1, 11}}),
    };
    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    facts.rekordboxPlaylists = {{"X", true, 10, 0, "X"}, {"X/X tracks", false, 11, 10, "X tracks"}};
    facts.currentSequence = 3;
    facts.fileExists = [](const std::string &) { return true; };

    const auto created = [](const EngineUpdateProposal &p, const std::string &path) {
        for (const auto &c : p.playlistsToCreate) {
            if (c.path == path) {
                return &c;
            }
        }
        return static_cast<const decltype(p.playlistsToCreate)::value_type *>(nullptr);
    };

    // No pairs: today's plan, the child is a playlist of its own.
    const EngineUpdateProposal unpaired = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
    assert(created(unpaired, "X/X tracks") != nullptr);

    facts.tracksChildren = {{"rekordbox", 10, 11, 77, "X"}};
    const EngineUpdateProposal paired = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
    assert(created(paired, "X/X tracks") == nullptr);
    assert(created(paired, "X") != nullptr && !created(paired, "X")->folder);

    std::vector<Track> foldedFirst = rekordbox;
    EngineUpdateStickFacts once = facts;
    application::foldEngineUpdateTracksChildren(foldedFirst, once);
    assert(once.tracksChildrenFolded);
    assert(foldedFirst[0].playlists.size() == 1 && foldedFirst[0].playlists[0].name == "X");
    assert(foldedFirst[0].playlists[0].playlistId == 10);
    const EngineUpdateProposal twice = EngineUpdatePlanner::plan(buildEngineUpdateInput(foldedFirst, {}, once));
    assert(created(twice, "X/X tracks") == nullptr);
    assert(created(twice, "X") != nullptr && !created(twice, "X")->folder);

    // The child gone: the pair is handed on, for the planner to ask.
    facts.tracksChildren = {{"rekordbox", 10, 99, 77, "X"}};
    const EngineUpdateInput gone = buildEngineUpdateInput(rekordbox, {}, facts);
    assert(gone.tracksChildrenGone.size() == 1 && gone.tracksChildrenGone[0].childId == 99);
}

void testFileExistsUnder()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path()
        / ("plan_engine_update_test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "Contents" / "A");
    std::ofstream(root / "Contents" / "A" / "a.mp3") << "x";
    const auto exists = application::fileExistsUnder(pathToUtf8(root));
    assert(exists("Contents/A/a.mp3"));
    assert(!exists("Contents/A/b.mp3"));
    assert(!exists("Contents/A"));  // a directory is not a file
    assert(!exists(""));
    fs::remove_all(root);
}

// A track the DJ deleted, which rekordbox exported again: unticked with the
// reason, and with it its place in a playlist; another track at its path is
// a new one, and what may be it is unticked too.
void testDeletedBefore()
{
    const std::string path = "Contents/A/a.mp3";
    const DeletedTrack gone{"2001-12-25", "Artist", "a.mp3", 201.0, path};
    const auto ask = [&](const DeletedTrack &deleted, const Track &now, const std::string &at) {
        return application::DeletedTracks({deleted}).find(now, at);
    };
    const Track same = track("rekordbox", "1", "/media/me/STICK/" + path);
    const auto it = ask(gone, same, path);
    assert(it && it->sure && it->day == "25 December 2001");
    const auto today = std::chrono::year_month_day{std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
    DeletedTrack thisYear = gone;
    thisYear.date = std::to_string(static_cast<int>(today.year())) + "-03-07";
    assert(ask(thisYear, same, path)->day == "7 March");
    thisYear.date = "soon";
    assert(ask(thisYear, same, path)->sure && ask(thisYear, same, path)->day.empty());

    // At another path with its artist, title and length: it may be it,
    // under a folder rekordbox names after an album changed since.
    const auto elsewhere = ask(gone, same, "Contents/A/New Album/a.mp3");
    assert(elsewhere && !elsewhere->sure && elsewhere->elsewhere);
    for (int differs = 0; differs < 4; ++differs) {
        Track some = same;
        DeletedTrack was = gone;
        if (differs == 0) {
            some.title = "Other";
        } else if (differs == 1) {
            some.artist = "Someone";
        } else if (differs == 2) {
            some.durationSeconds = 320.0;
        } else {
            was.lengthSeconds = 0.0;
        }
        assert(!ask(was, some, "Contents/A/New Album/a.mp3") && "another path and not all three: another track");
    }
    // Nothing of it but the path: another track.
    Track other = same;
    other.title = "Other";
    other.artist = "Someone";
    other.durationSeconds = 320.0;
    assert(!ask(gone, other, path));
    // Anything between may be it.
    for (int fits = 0; fits < 3; ++fits) {
        Track some = other;
        (fits == 0 ? some.title : some.artist) = fits == 0 ? same.title : same.artist;
        if (fits == 2) {
            some.artist = other.artist;
            some.durationSeconds = same.durationSeconds;
        }
        const auto may = ask(gone, some, path);
        assert(may && !may->sure);
    }
    Track unknown = same;
    unknown.durationSeconds = 0.0;
    assert(ask(gone, unknown, path) && !ask(gone, unknown, path)->sure);
    // The accent written otherwise: its twin, or it.
    DeletedTrack accent = gone;
    accent.stickRelativePath = "Contents/Caf\xC3\xA9.mp3";
    assert(ask(accent, same, "Contents/Caf\xC3\xA9.mp3")->sure);
    assert(!ask(accent, same, "Contents/Cafe\xCC\x81.mp3")->sure);

    const std::string root = "/media/me/STICK";
    const std::vector<Track> rekordbox = {track("rekordbox", "1", root + "/" + path, {{"List", 0}}),
                                          track("rekordbox", "2", root + "/Contents/B/b.mp3", {{"List", 1}}),
                                          track("rekordbox", "3", root + "/Contents/C/c.mp3", {{"List", 2}})};
    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    facts.rekordboxPlaylists = {{"List", false, 7}};
    facts.currentSequence = 15132;
    DeletedTrack maybe = gone;
    maybe.stickRelativePath = "Contents/B/b.mp3";
    facts.deletedTracks = {gone, maybe};
    const auto check = [&](const EngineUpdateProposal &p) {
        assert(p.tracksToAdd.size() == 3);
        for (const auto &add : p.tracksToAdd) {
            const std::string &why = add.header.reasonText;
            if (add.rekordbox.sourceId == "1") {
                assert(!add.header.checkedByDefault && add.header.reason == EngineUpdateReason::DeletedBefore);
                assert(why == "You deleted this track on 25 December 2001. rekordbox has exported it again. Tick it to have it in "
                              "Engine DJ.");
            } else if (add.rekordbox.sourceId == "2") {
                assert(!add.header.checkedByDefault && add.header.reason == EngineUpdateReason::DeletedBefore);
                assert(why == "You deleted a track with this file name on 25 December 2001. Seabass cannot tell whether "
                              "this is the same one. Tick it to have it in Engine DJ.");
            } else {
                assert(add.header.checkedByDefault && add.header.reason != EngineUpdateReason::DeletedBefore);
            }
        }
        // Its place in the playlist goes with the track, or the save would
        // bring it along; the playlist and the third track stay ticked.
        assert(p.membership.size() == 3);
        for (const auto &member : p.membership) {
            assert(member.header.checkedByDefault == (member.track.sourceId == "3"));
            assert(member.header.forDeletedTrack != (member.track.sourceId == "3"));
            assert(member.header.untickedWithTrack != (member.track.sourceId == "3"));
        }
        assert(!p.playlistsToCreate[0].header.forDeletedTrack);
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].header.checkedByDefault);
    };
    check(EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts)));

    // #506: deleted before and its names unread: one "Tick it", not two.
    {
        std::vector<Track> unread = rekordbox;
        unread[0].namesUnread = true;
        const auto p = EngineUpdatePlanner::plan(buildEngineUpdateInput(unread, {}, facts));
        const auto first = std::find_if(p.tracksToAdd.begin(), p.tracksToAdd.end(),
                                        [](const auto &add) { return add.rekordbox.sourceId == "1"; });
        assert(first != p.tracksToAdd.end() && !first->header.checkedByDefault);
        assert(first->header.reasonText
               == "You deleted this track on 25 December 2001. rekordbox has exported it again. Tick it to have it in "
                  "Engine DJ. Its title, artist, album or key could not be read from export.pdb, so Engine DJ would get it "
                  "without them, and no later Sync puts them in. Export your library from rekordbox again.");
    }

    // A record from before the delete lists the track in both libraries:
    // Engine lacks it because the DJ deleted it, not by a choice in Engine.
    RekordboxBaseline record;
    record.pdbSequence = 15000;
    BaselineTrack was;
    was.pathKey = "contents/a/a.mp3";
    was.stickRelativePath = path;
    record.tracks = {was};
    facts.baseline = record;
    check(EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts)));
    facts.deletedTracks.clear();
    const auto without = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
    assert(without.tracksToAdd.size() == 2 && without.engineOwnKept.size() == 1);

    // Without a day: it may only have been left out of a Sync.
    facts.baseline.reset();
    facts.deletedTracks = {gone, maybe};
    for (auto &one : facts.deletedTracks) {
        one.date.clear();
    }
    for (const auto &add : EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts)).tracksToAdd) {
        const std::string &id = add.rekordbox.sourceId;
        assert(id != "1" || add.header.reasonText == "You deleted this track or left it out in an earlier Sync. Tick it to have it "
                                                    "in Engine DJ.");
        assert(id != "2" || add.header.reasonText.rfind("You deleted or left out a track with this file name in an earlier Sync. ", 0) == 0);
        assert(add.header.checkedByDefault == (id == "3"));
    }

    // A playlist of nothing but deleted tracks is unticked with them, and so
    // is the folder that holds only that; one that rekordbox keeps empty is
    // created as ever.
    facts.baseline.reset();
    facts.deletedTracks = {gone};
    facts.rekordboxPlaylists = {{"Folder", true, 3}, {"Folder/Gone", false, 7, 3}, {"List", false, 8}, {"Empty", false, 9}};
    const std::vector<Track> apart = {track("rekordbox", "1", root + "/" + path, {{"Folder/Gone", 0}}),
                                      track("rekordbox", "3", root + "/Contents/C/c.mp3", {{"List", 0}})};
    const auto lists = EngineUpdatePlanner::plan(buildEngineUpdateInput(apart, {}, facts));
    assert(lists.playlistsToCreate.size() == 4);
    for (const auto &create : lists.playlistsToCreate) {
        const bool onlyDeleted = create.path.rfind("Folder", 0) == 0;
        assert(create.header.checkedByDefault != onlyDeleted && create.header.forDeletedTrack == onlyDeleted);
        assert(create.header.untickedWithTrack == onlyDeleted);
    }
}

// What the DJ deleted cannot be read: no new track is ticked, each says
// why, and the page says it once above them. They still wait to be synced.
void testDeletionsUnread()
{
    const std::string root = "/media/me/STICK";
    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    facts.rekordboxPlaylists = {{"List", false, 7}};
    facts.currentSequence = 15132;
    const std::vector<Track> rekordbox = {track("rekordbox", "1", root + "/Contents/A/a.mp3", {{"List", 0}})};
    const std::string said = "could not read which tracks you deleted";
    const std::string newer = "Update Seabass, or look through";
    const auto known = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
    assert(known.tracksToAdd.at(0).header.checkedByDefault);
    assert(application::engineUpdateIntroText(known).find(said) == std::string::npos);
    facts.deletionNotes = domain::DeletionNotes::Unreadable;
    for (const bool recorded : {false, true}) {
        if (recorded) {
            facts.baseline = RekordboxBaseline{};
            facts.baseline->pdbSequence = 15000;
        }
        const auto p = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
        const auto &header = p.tracksToAdd.at(0).header;
        assert(!header.checkedByDefault && header.reason == EngineUpdateReason::DeletionsUnread && !header.forDeletedTrack);
        assert(header.reasonText.find(said) != std::string::npos);
        assert(p.membership.size() == 1 && !p.membership[0].header.checkedByDefault && !p.membership[0].header.forDeletedTrack);
        assert(p.playlistsToCreate.size() == 1 && !p.playlistsToCreate[0].header.checkedByDefault
               && !p.playlistsToCreate[0].header.forDeletedTrack && "nor is the playlist, which would be made empty");
        const std::string intro = application::engineUpdateIntroText(p);
        assert(intro.find(said) != std::string::npos);
        assert(intro.find("and is selected") == std::string::npos && "it does not say the opposite as well");
    }
    // With a track Engine has in it, the playlist is wanted all the same.
    {
        const std::vector<Track> both = {rekordbox[0], track("rekordbox", "2", root + "/Contents/A/b.mp3", {{"List", 1}})};
        const auto p = EngineUpdatePlanner::plan(
            buildEngineUpdateInput(both, {track("engine", "9", root + "/Contents/A/b.mp3")}, facts));
        assert(p.tracksToAdd.size() == 1 && !p.tracksToAdd[0].header.checkedByDefault);
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].header.checkedByDefault);
    }
    facts.deletionNotes = domain::DeletionNotes::NewerSeabass;
    const auto later = EngineUpdatePlanner::plan(buildEngineUpdateInput(rekordbox, {}, facts));
    assert(!later.tracksToAdd.at(0).header.checkedByDefault);
    assert(application::engineUpdateIntroText(later).find(newer) != std::string::npos);
    // Nothing new on the stick: nothing to say.
    facts.baseline.reset();
    facts.deletionNotes = domain::DeletionNotes::Unreadable;
    assert(application::engineUpdateIntroText(EngineUpdatePlanner::plan(buildEngineUpdateInput({}, {}, facts))).find(said)
           == std::string::npos);
}

// Each path is made a key once, whatever the number of notes: 20,000 tracks
// against 1,000 of them were 20 million (tens of seconds).
void testDeletedCost()
{
    const std::string root = "/media/me/STICK";
    EngineUpdateStickFacts facts;
    facts.stickRoot = root;
    std::vector<Track> rekordbox;
    for (int i = 0; i < 20000; ++i) {
        rekordbox.push_back(track("rekordbox", std::to_string(i + 1), root + "/Contents/" + std::to_string(i) + ".mp3"));
    }
    for (int i = 0; i < 1000; ++i) {
        facts.deletedTracks.push_back({"2001-12-25", "Artist", std::to_string(i) + ".mp3", 201.0, "Contents/" + std::to_string(i) + ".mp3"});
    }
    const std::uint64_t before = application::DeletedTracks::keysComputedForTesting();
    const auto in = buildEngineUpdateInput(std::move(rekordbox), {}, std::move(facts));
    const std::uint64_t keys = application::DeletedTracks::keysComputedForTesting() - before;
    std::cout << "20000 tracks, 1000 deleted: " << keys << " keys\n";
    assert(in.deletedBefore.size() == 1000 && keys == 21000);
}

}  // namespace

int main()
{
    testStickRelativePath();
    testPathFunctionsAndFacts();
    testPlanFromBuiltInput();
    testTwinCopyPairsWithItsOwnRow();
    testTracksChildrenFold();
    testFileExistsUnder();
    testDeletedBefore();
    testDeletionsUnread();
    testDeletedCost();
    std::cout << "plan_engine_update_test: all passed\n";
    return 0;
}
