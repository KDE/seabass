// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Sync after rekordbox Export beside two files that share a path key (#474):
// "Café" with é as one character, and as e plus an accent. Each is a track of
// its own, whichever of them rekordbox, Engine and the record of the last
// export name; one file in two spellings stays one track; and where the stick
// cannot tell, it is asked and nothing is ticked. A record with both says they
// were two tracks, also once one of the files is gone. On real files, so it skips
// itself where the disk takes both forms for one name.

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace seabass;
using namespace seabass::domain;
namespace fs = std::filesystem;

namespace
{

const std::string Composed = "Contents/Caf\xC3\xA9.mp3";
const std::string Decomposed = "Contents/Cafe\xCC\x81.mp3";
const std::string Capitals = "Contents/CAF\xC3\x89.mp3";  // a third spelling of the key
const std::string Alone = "Contents/alone.mp3";

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

fs::path stickRoot()
{
    return testing::scratchRoot() / "sync_twin_files";
}

void putFiles(const std::vector<std::string> &files)
{
    fs::remove_all(stickRoot());
    fs::create_directories(stickRoot() / "Contents");
    for (const std::string &file : files) {
        std::ofstream(stickRoot() / pathFromUtf8(file)) << file;
    }
}

Track row(const std::string &format, const std::string &id, const std::string &file, int rating,
          std::vector<PlaylistMembership> playlists = {})
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = pathToUtf8(stickRoot() / pathFromUtf8(file));
    t.filename = file.substr(file.rfind('/') + 1);
    t.title = "Title of " + id;  // no two alike: only the files pair them
    t.artist = "Artist";
    t.durationSeconds = 200.0;
    t.bpm = 120.0;
    t.fileSizeBytes = 1000;
    t.rating = rating;
    t.comment = "comment of " + id;
    t.cues = {CuePoint{CuePoint::Kind::Hot, 1, rating * 10000.0, "", ""}};
    t.playlists = std::move(playlists);
    return t;
}

// The record of an export that had these files, under the key alone, as
// every Seabass before #474 wrote it.
RekordboxBaseline recordOf(const std::vector<std::string> &files, int rating)
{
    RekordboxBaseline record;
    record.pdbSequence = 5;
    record.marksOwnAdditions = true;  // nothing marked Seabass's (#559): all of it rekordbox's
    for (const std::string &file : files) {
        const Track was = row("rekordbox", "1", file, rating);
        BaselineTrack t;
        t.pathKey = application::normalizedPathKey(file);
        t.stickRelativePath = file;
        t.rating = was.rating;
        t.comment = was.comment;
        t.bpm = was.bpm;
        t.durationMs = 200000;
        t.cues = {BaselineCue{was.cues[0], ValueOrigin::Rekordbox}};
        record.tracks.push_back(std::move(t));
    }
    return record;
}

EngineUpdateInput inputOf(const std::vector<Track> &rekordbox, const std::vector<Track> &engine,
                          std::optional<RekordboxBaseline> record = std::nullopt,
                          std::vector<PlaylistInfo> playlists = {},
                          std::optional<std::vector<EnginePlaylistInfo>> engineLists = std::nullopt,
                          std::vector<DeletedTrack> deleted = {})
{
    application::EngineUpdateStickFacts facts;
    facts.stickRoot = pathToUtf8(stickRoot());
    facts.currentSequence = 6;
    facts.baseline = std::move(record);
    facts.deletedTracks = std::move(deleted);
    if (engineLists) {
        facts.enginePlaylists = std::move(*engineLists);
    } else {
        for (const PlaylistInfo &playlist : playlists) {
            facts.enginePlaylists.push_back({playlist.path, false, 1});
        }
    }
    facts.rekordboxPlaylists = std::move(playlists);
    for (const Track &track : engine) {
        facts.enginePdbImportKey[track.sourceId] = 0;
    }
    facts.fileExists = application::fileExistsUnder(facts.stickRoot);
    return application::buildEngineUpdateInput(rekordbox, engine, std::move(facts));
}

// Nothing of a rating, a comment or a cue goes from one row to the other,
// and nothing about them is asked.
bool nothingCrosses(const EngineUpdateProposal &p)
{
    return p.metadataToEngine.empty() && p.cuesToEngine.empty() && p.cueMovesToEngine.empty()
        && p.cuesToRekordbox.empty() && p.restoresToRekordbox.empty()
        && std::none_of(p.conflicts.begin(), p.conflicts.end(), [](const EngineUpdateConflict &c) {
               return c.header.key.rfind("track:", 0) != 0;
           });
}

bool nothingTicked(const EngineUpdateProposal &p)
{
    const auto none = [](const auto &rows) {
        return std::none_of(rows.begin(), rows.end(), [](const auto &r) { return r.header.checkedByDefault; });
    };
    return none(p.tracksToAdd) && none(p.tracksToRemove) && none(p.metadataToEngine) && none(p.cuesToEngine)
        && none(p.cuesToRekordbox) && none(p.membership) && none(p.restoresToRekordbox) && none(p.conflicts);
}

// The one conflict takes Engine's row `id` out, or keeps it.
bool asksToRemove(const EngineUpdateProposal &p, const std::string &id)
{
    if (p.conflicts.size() != 1 || p.conflicts[0].rekordboxChoice.size() != 1 || !p.conflicts[0].engineChoice.empty()) {
        return false;
    }
    const auto *remove = std::get_if<TrackToRemove>(&p.conflicts[0].rekordboxChoice.front());
    return remove && remove->engine.sourceId == id;
}

bool says(const EngineUpdateProposal &p, const std::string &words)
{
    return std::any_of(p.conflicts.begin(), p.conflicts.end(), [&words](const EngineUpdateConflict &c) {
        return c.header.reasonText.find(words) != std::string::npos;
    });
}

}  // namespace

int main()
{
    putFiles({Composed, Decomposed, Alone});
    if (std::distance(fs::directory_iterator(stickRoot() / "Contents"), fs::directory_iterator()) != 3) {
        std::cout << "SKIPPED on a disk that takes both forms of an accent for one name\n";
        return 0;
    }

    // Library Health put OneLibrary's and Engine's names right (#501), and
    // export.pdb, which can't take it, has the other form. One file: nothing
    // new, with the record of the last export and without.
    for (const auto &[inPdb, onStick] : {std::pair(Decomposed, Composed), std::pair(Composed, Decomposed)}) {
        putFiles({onStick, Alone});
        const std::string way = inPdb == Composed ? " (export.pdb has the composed one)" : " (export.pdb has the decomposed one)";
        const auto same = [](Track track) {
            track.title = "Joga";
            track.comment = "the same";
            return track;
        };
        const Track r = same(row("rekordbox", "1", inPdb, 3, {{"Peak", 1, 7}}));
        const Track e = same(row("engine", "10", onStick, 3, {{"Peak", 1, 1}}));
        RekordboxBaseline before = recordOf({inPdb}, 3);
        before.tracks[0].comment = "the same";
        before.playlists = {{7, 0, false, "Peak", {before.tracks[0].pathKey}}};
        for (const auto &record : {std::optional<RekordboxBaseline>(), std::optional<RekordboxBaseline>(before)}) {
            const auto p = EngineUpdatePlanner::plan(inputOf({r}, {e}, record, {{"Peak", false, 7}}));
            require(nothingCrosses(p) && p.tracksToAdd.empty() && p.tracksToRemove.empty() && p.membership.empty()
                        && p.conflicts.empty(),
                    "after the names were put right, Sync sees nothing new" + way);
        }
    }
    putFiles({Composed, Decomposed, Alone});

    for (const auto &[ours, theirs] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = ours == Composed ? " (rekordbox has the composed one)" : " (rekordbox has the decomposed one)";
        const Track r = row("rekordbox", "1", ours, 5);
        const Track e = row("engine", "10", theirs, 2);

        // a. rekordbox lists one of the files, Engine the other.
        {
            const auto p = EngineUpdatePlanner::plan(inputOf({r}, {e}));
            require(nothingCrosses(p), "rating, comment and cues stay off the other file's row" + way);
            require(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].stickRelativePath == ours
                        && p.tracksToAdd[0].header.checkedByDefault,
                    "rekordbox's file is a track to add" + way);
            require(p.tracksToRemove.empty() && p.conflicts.empty() && p.engineOwnKept.size() == 1
                        && p.engineOwnKept[0].engine.sourceId == "10",
                    "and the other is Engine's own" + way);
            const auto known = EngineUpdatePlanner::plan(inputOf({r}, {e}, recordOf({ours}, 1)));
            require(nothingCrosses(known) && known.tracksToRemove.empty(), "nor with a record of the last export" + way);
        }
        // b. rekordbox dropped the file the record has.
        {
            const auto p = EngineUpdatePlanner::plan(inputOf({}, {e}, recordOf({ours}, 1)));
            require(p.tracksToRemove.empty() && p.conflicts.empty() && nothingTicked(p),
                    "a file rekordbox dropped does not take the other's row along" + way);
        }
        // Both in both: each with its own row, and no advice to clean up.
        {
            const Track r2 = row("rekordbox", "2", theirs, 2);
            const Track e2 = row("engine", "11", ours, 5);
            const auto level = EngineUpdatePlanner::plan(inputOf({r, r2}, {e, e2}));
            require(level.tracksToAdd.empty() && level.tracksToRemove.empty(), "both files are in both libraries" + way);
            require(std::none_of(level.conflicts.begin(), level.conflicts.end(),
                                 [](const auto &c) { return c.header.reason == EngineUpdateReason::DuplicateEngineRows; }),
                    "two files are not one file listed twice" + way);
            RekordboxBaseline before = recordOf({ours, theirs}, 1);
            before.tracks[1].rating = 2;
            const auto changed = EngineUpdatePlanner::plan(inputOf({r, r2}, {e, row("engine", "11", ours, 1)}, before));
            const auto rating = std::find_if(changed.metadataToEngine.begin(), changed.metadataToEngine.end(),
                                             [](const MetadataEdit &m) { return m.field == MetadataEdit::Field::Rating; });
            require(rating != changed.metadataToEngine.end() && rating->engine.sourceId == "11" && rating->rating == 5
                        && std::none_of(changed.metadataToEngine.begin(), changed.metadataToEngine.end(),
                                        [](const MetadataEdit &m) { return m.engine.sourceId == "10"; }),
                    "a new rating goes to its own file's row" + way);
            // A record with both under one key: the one rekordbox dropped goes.
            const auto dropped = EngineUpdatePlanner::plan(inputOf({r}, {e, e2}, recordOf({ours, theirs}, 1)));
            require(dropped.tracksToRemove.size() == 1 && dropped.tracksToRemove[0].engine.sourceId == "10",
                    "of two files the record has, the dropped one is offered for removal" + way);
            // A playlist of rekordbox's with one of them.
            const auto listed = EngineUpdatePlanner::plan(inputOf({row("rekordbox", "1", ours, 5, {{"Peak", 1, 7}}), r2},
                                                                  {e, e2}, std::nullopt, {{"Peak", false, 7}}));
            require(listed.membership.size() == 1 && listed.membership[0].track.sourceId == "1",
                    "a playlist takes its own one of them" + way);
        }
        // A record with both under one key, and that key in a playlist: which
        // of them was in it is not known, so neither is put in or taken out
        // on its word.
        {
            RekordboxBaseline before = recordOf({ours, theirs}, 1);
            before.tracks[0].rating = 5;
            before.tracks[1].rating = 2;
            before.playlists = {{7, 0, false, "Peak", {before.tracks[0].pathKey}}};
            const std::vector<PlaylistInfo> peak = {{"Peak", false, 7}};
            const Track listed = row("rekordbox", "1", ours, 5, {{"Peak", 1, 7}});
            const Track r2 = row("rekordbox", "2", theirs, 2);
            const Track e2 = row("engine", "11", ours, 5);
            const std::string words = "cannot tell which of the files";

            // The DJ took it out in Engine, or rekordbox put it in.
            const auto in = inputOf({listed, r2}, {e, e2}, before, peak);
            const auto p = EngineUpdatePlanner::plan(in);
            require(p.membership.size() == 1 && p.membership[0].kind == MembershipEdit::Kind::Add
                        && p.membership[0].track.sourceId == "1",
                    "the track Engine's playlist lacks is offered" + way);
            require(!p.membership[0].header.checkedByDefault, "but not ticked" + way);
            require(p.membership[0].header.reasonText.find(words) != std::string::npos, "and the row says why" + way);

            // Left as it is, it is no surer the next time.
            const std::string item = p.membership[0].header.key;
            auto left = nextBaseline(&*in.baseline, {listed, r2}, peak, 6, {item}, {}, {}, in.stickRelativeOf, in.pathKeyOf);
            settleItemOrigins(left, &*in.baseline, {}, {}, nullptr);  // as the page records it (#559)
            const auto again = EngineUpdatePlanner::plan(inputOf({listed, r2}, {e, e2}, left, peak));
            require(again.membership.size() == 1 && !again.membership[0].header.checkedByDefault,
                    "nor is it ticked at the sync after" + way);
            // Put in, the record knows, and a later change is an ordinary one.
            auto put = nextBaseline(&*in.baseline, {listed, r2}, peak, 6, {item}, {item}, {}, in.stickRelativeOf, in.pathKeyOf);
            settleItemOrigins(put, &*in.baseline, {item}, {}, nullptr);
            const auto out = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", ours, 5), r2}, {e, row("engine", "11", ours, 5, {{"Peak", 1, 1}})}, put, peak));
            require(out.membership.size() == 1 && out.membership[0].kind == MembershipEdit::Kind::Remove
                        && out.membership[0].header.checkedByDefault,
                    "once put in, it is known" + way);

            // In both libraries, at another place: who moved it?
            const Track three = row("rekordbox", "3", Alone, 3, {{"Peak", 1, 7}});
            const Track moved = row("rekordbox", "1", ours, 5, {{"Peak", 2, 7}});
            RekordboxBaseline ordered = before;
            RekordboxBaseline alone = recordOf({Alone}, 3);
            ordered.tracks.push_back(alone.tracks[0]);
            ordered.playlists[0].members = {alone.tracks[0].pathKey, before.tracks[0].pathKey};
            const auto order = EngineUpdatePlanner::plan(
                inputOf({three, moved, r2},
                        {e, row("engine", "11", ours, 5, {{"Peak", 1, 1}}), row("engine", "12", Alone, 3, {{"Peak", 2, 1}})},
                        ordered, peak));
            require(!order.membership.empty()
                        && std::all_of(order.membership.begin(), order.membership.end(),
                                       [&](const MembershipEdit &m) {
                                           return m.header.key == orderItemKey(7) && !m.header.checkedByDefault
                                               && m.header.reasonText.find(words) != std::string::npos;
                                       }),
                    "an order changed on the player is not ticked to be put back" + way);

            // rekordbox took it out, or the DJ put it in in Engine.
            const auto theirsOnly = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", ours, 5), r2}, {e, row("engine", "11", ours, 5, {{"Peak", 1, 1}})}, before, peak));
            const auto asked = std::find_if(theirsOnly.conflicts.begin(), theirsOnly.conflicts.end(),
                                            [&item](const EngineUpdateConflict &c) { return c.header.key == item; });
            require(theirsOnly.membership.empty() && asked != theirsOnly.conflicts.end()
                        && !asked->header.checkedByDefault && asked->rekordboxChoice.size() == 1 && says(theirsOnly, words),
                    "a track only Engine's playlist has is asked about" + way);

            // Engine's playlist has another copy of the song, of a file
            // rekordbox does not list: it only goes where the track goes in.
            Track copy = row("engine", "12", Alone, 5, {{"Peak", 1, 1}});
            copy.title = listed.title;
            const auto swap = EngineUpdatePlanner::plan(inputOf({listed, r2}, {e, e2, copy}, before, peak));
            const auto has = [&swap](MembershipEdit::Kind kind, const std::string &id) {
                return std::any_of(swap.membership.begin(), swap.membership.end(), [&](const MembershipEdit &m) {
                    return m.kind == kind && m.track.sourceId == id;
                });
            };
            require(swap.membership.size() == 2 && has(MembershipEdit::Kind::Add, "1") && has(MembershipEdit::Kind::Remove, "12"),
                    "the track is offered in place of the other copy" + way);
            require(nothingTicked(swap), "and neither half of that is ticked" + way);
        }
        // A rating and a pad the DJ said no to, under the key both had.
        {
            RekordboxBaseline before = recordOf({ours, theirs}, 3);
            for (BaselineTrack &t : before.tracks) {
                t.comment = "";
            }
            const auto said = [](Track t) {
                t.comment = "";
                return t;
            };
            const std::vector<Track> rekordbox = {said(row("rekordbox", "1", ours, 5)), said(row("rekordbox", "2", theirs, 3))};
            const std::vector<Track> engine = {said(row("engine", "10", theirs, 3)), said(row("engine", "11", ours, 3))};
            const auto offered = EngineUpdatePlanner::plan(inputOf(rekordbox, engine, before));
            require(offered.metadataToEngine.size() == 1 && offered.metadataToEngine[0].header.checkedByDefault
                        && offered.cuesToEngine.size() == 1 && offered.cuesToEngine[0].header.checkedByDefault,
                    "rekordbox's rating and pad are offered" + way);
            const std::string shared = before.tracks[0].pathKey;
            before.declined[ratingItemKey(shared)] = offered.metadataToEngine[0].header.rekordboxState;
            for (const CueItemState &item : offered.cuesToEngine[0].header.cueItems) {
                auto cue = parseItemKey(item.key);
                cue->pathKey = shared;
                before.declined[itemKey(*cue)] = item.rekordboxState;
            }
            const auto again = EngineUpdatePlanner::plan(inputOf(rekordbox, engine, before));
            require(again.metadataToEngine.size() == 1 && !again.metadataToEngine[0].header.checkedByDefault
                        && again.metadataToEngine[0].header.reasonText.find("left this out") != std::string::npos,
                    "a rating declined for one of the two is not ticked" + way);
            require(again.cuesToEngine.size() == 1 && !again.cuesToEngine[0].header.checkedByDefault,
                    "nor is a pad" + way);
            // Another one since: rekordbox changed it after the no.
            const auto newer = EngineUpdatePlanner::plan(
                inputOf({said(row("rekordbox", "1", ours, 4)), rekordbox[1]}, engine, before));
            require(newer.metadataToEngine.size() == 1 && newer.metadataToEngine[0].header.checkedByDefault,
                    "a rating changed after that is offered as any" + way);
        }
        // The record made after such a sync holds both, and reads as level.
        {
            const Track r2 = row("rekordbox", "2", theirs, 2);
            const std::vector<Track> engine = {row("engine", "10", theirs, 2), row("engine", "11", ours, 5)};
            const auto in = inputOf({r, r2}, engine);
            auto next = nextBaseline(nullptr, {r, r2}, {}, 6, {}, {}, {}, in.stickRelativeOf, in.pathKeyOf);
            next.marksOwnAdditions = true;  // a record that knows both tracks are rekordbox's (#559)
            require(next.tracks.size() == 2 && next.tracks[0].pathKey != next.tracks[1].pathKey,
                    "the record holds each file under a key of its own" + way);
            const auto dropped = EngineUpdatePlanner::plan(inputOf({r2}, engine, next));
            require(dropped.tracksToRemove.size() == 1 && dropped.tracksToRemove[0].engine.sourceId == "11",
                    "and a file dropped later is that one" + way);
        }
    }

    // c. It cannot be told: a third spelling beside two files may mean either.
    for (const std::string &ours : {Composed, Decomposed}) {
        const Track r = row("rekordbox", "1", ours, 5);
        const Track e = row("engine", "10", Capitals, 2);
        const auto p = EngineUpdatePlanner::plan(inputOf({r}, {e}));
        require(p.conflicts.size() == 1 && nothingTicked(p) && nothingCrosses(p), "a row that may mean either is asked about: " + ours);
        require(p.tracksToAdd.empty() && p.tracksToRemove.empty() && p.metadataToEngine.empty(), "and nothing is planned for it: " + ours);
        const auto gone = EngineUpdatePlanner::plan(inputOf({}, {e}, recordOf({ours}, 1)));
        require(gone.tracksToRemove.empty() && gone.conflicts.size() == 1 && nothingTicked(gone),
                "nor is it removed unasked: " + ours);
    }
    // The dropped file is off the stick, and the one there is spelled
    // otherwise: the same file, or the other one?
    for (const auto &[was, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        putFiles({there, Alone});
        const auto p = EngineUpdatePlanner::plan(inputOf({}, {row("engine", "10", there, 2)}, recordOf({was}, 1)));
        require(p.tracksToRemove.empty() && p.conflicts.size() == 1 && nothingTicked(p),
                "with the dropped file gone, a removal is asked about: " + there);
        require(p.conflicts[0].rekordboxChoice.size() == 1 && p.conflicts[0].engineChoice.empty()
                    && !p.conflicts[0].rekordboxSide.empty() && !p.conflicts[0].engineSide.empty(),
                "with both answers to pick: " + there);
    }

    // d. One file in two spellings, and none at all, are one track.
    for (const std::vector<std::string> &files : {std::vector<std::string>{Composed, Alone}, std::vector<std::string>{Decomposed, Alone},
                                                std::vector<std::string>{Alone}}) {
        putFiles(files);
        for (const auto &[ours, theirs] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", ours, 5)}, {row("engine", "10", theirs, 1)}, recordOf({ours}, 1)));
            require(p.tracksToAdd.empty() && p.tracksToRemove.empty()
                        && std::any_of(p.metadataToEngine.begin(), p.metadataToEngine.end(),
                                       [](const MetadataEdit &m) {
                                           return m.engine.sourceId == "10" && m.field == MetadataEdit::Field::Rating
                                               && m.rating == 5 && m.header.checkedByDefault;
                                       }),
                    "one file in two spellings is one track: " + ours + ", " + files.front());
        }
    }
    // In another letter case, no stick holds two: removed as before.
    putFiles({Composed, Alone});
    {
        const auto p = EngineUpdatePlanner::plan(inputOf({}, {row("engine", "10", Composed, 2)}, recordOf({Capitals}, 1)));
        require(p.tracksToRemove.size() == 1 && p.tracksToRemove[0].header.checkedByDefault,
                "a dropped track in another letter case is removed as before");
    }

    // e. Both files are in the record, and the audio of one is gone.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        for (const std::vector<std::string> &files : {std::vector<std::string>{there, Alone}, std::vector<std::string>{Alone}}) {
            putFiles(files);
            const std::string at = way + (files.size() == 1 ? ", and so is the other" : "");
            const RekordboxBaseline both = recordOf({gone, there}, 2);
            const Track r = row("rekordbox", "1", there, 2);
            const Track e = row("engine", "11", there, 2);
            const Track old = row("engine", "10", gone, 2);

            // rekordbox dropped the gone one, and Engine still lists both.
            const auto p = EngineUpdatePlanner::plan(inputOf({r}, {old, e}, both));
            require(!says(p, "Clean Up"), "two tracks are not one to clean up" + at);
            require(nothingTicked(p) && nothingCrosses(p) && p.tracksToAdd.empty() && p.tracksToRemove.empty(),
                    "nothing is planned that is not sure" + at);
            require(asksToRemove(p, "10") && says(p, "two tracks"), "the dropped one is asked about, and why" + at);
            require(!says(p, "only entry"), "Engine has the other one too" + at);

            // Out of Engine too: the other one's rating is Engine's own
            // change, whatever the record has for the one that is gone.
            RekordboxBaseline rated = both;
            rated.tracks[0].rating = 5;
            rated.tracks[0].comment = "comment of 11";
            rated.tracks[1].rating = 3;
            const auto edited = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 3)}, {row("engine", "11", there, 5)}, rated));
            require(edited.metadataToEngine.empty(), "a change made in Engine is not overwritten" + at);
            require(std::none_of(edited.conflicts.begin(), edited.conflicts.end(),
                                 [](const auto &c) { return c.header.key.rfind("rating:", 0) == 0; }),
                    "nor asked about" + at);

            // rekordbox lists one of them, Engine the other. Or it is one
            // file, which an older Seabass had recorded twice.
            for (const auto &[ours, theirs] : {std::pair(gone, there), std::pair(there, gone)}) {
                const auto crossed = EngineUpdatePlanner::plan(
                    inputOf({row("rekordbox", "1", ours, 5)}, {row("engine", "10", theirs, 1)}, both));
                require(nothingTicked(crossed) && nothingCrosses(crossed) && crossed.tracksToAdd.empty()
                            && crossed.tracksToRemove.empty(),
                        "one in each library: nothing is ticked" + at);
                require(asksToRemove(crossed, "10") && says(crossed, "two tracks"), "and Engine's is asked about" + at);
                require(says(crossed, "Engine DJ's only entry"), "with what Remove takes, if they are one file" + at);
            }

            // Both in both: nothing to do, and nothing to clean up.
            Track r2 = row("rekordbox", "2", gone, 2);
            r2.comment = r.comment;  // as recorded
            const auto level = EngineUpdatePlanner::plan(inputOf({r, r2}, {old, e}, both));
            require(level.conflicts.empty() && level.tracksToRemove.empty() && nothingTicked(level),
                    "both in both libraries are level" + at);

            // The one still listed, dropped as well, is that one.
            const auto dropped = EngineUpdatePlanner::plan(inputOf({}, {e}, both));
            require(dropped.tracksToRemove.size() == 1 && dropped.tracksToRemove[0].header.checkedByDefault,
                    "a recorded track rekordbox dropped is removed" + at);
        }
        // Without the record they may be one file or two: both ways on.
        putFiles({there, Alone});
        const auto p = EngineUpdatePlanner::plan(inputOf({row("rekordbox", "1", there, 2)},
                                                         {row("engine", "10", gone, 2), row("engine", "11", there, 2)},
                                                         recordOf({there}, 2)));
        require(p.conflicts.size() == 1 && nothingTicked(p) && says(p, "Library Health") && says(p, "Clean Up"),
                "two rows that may be two tracks say what to do for either" + way);
    }
    // In another letter case they were one track, recorded twice: as before.
    putFiles({Composed, Alone});
    {
        const RekordboxBaseline twice = recordOf({Capitals, Composed}, 2);
        const Track r = row("rekordbox", "1", Composed, 2);
        const auto p = EngineUpdatePlanner::plan(inputOf({r}, {row("engine", "10", Capitals, 2), row("engine", "11", Composed, 2)}, twice));
        require(p.conflicts.size() == 1 && p.conflicts[0].header.reason == EngineUpdateReason::DuplicateEngineRows
                    && p.tracksToRemove.empty() && nothingTicked(p),
                "one file listed twice in other capitals is one to clean up");
        const auto paired = EngineUpdatePlanner::plan(inputOf({r}, {row("engine", "10", Capitals, 2)}, twice));
        require(paired.conflicts.empty() && paired.tracksToRemove.empty() && paired.tracksToAdd.empty(),
                "and one in each library is one track");
    }

    // f. rekordbox lists two tracks of almost one name, one without its file,
    // and Engine only the row of one of them (#488). Engine's row goes into a
    // playlist of rekordbox's only where it is certainly the member's: else
    // nothing is ticked and the row says why.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        const std::vector<PlaylistInfo> peak = {{"Peak", false, 7}};
        const auto addTo = [](const EngineUpdateProposal &p) {
            std::vector<MembershipEdit> adds;
            std::copy_if(p.membership.begin(), p.membership.end(), std::back_inserter(adds), [](const MembershipEdit &m) {
                return m.kind == MembershipEdit::Kind::Add && m.playlistPath == "Peak";
            });
            return adds;
        };
        for (const bool listedFirst : {true, false}) {
            const std::string at = way + (listedFirst ? "" : ", the other listed first");
            const auto inOrder = [listedFirst](const Track &listed, const Track &other) {
                return listedFirst ? std::vector<Track>{listed, other} : std::vector<Track>{other, listed};
            };
            // The one with its file is in the playlist; Engine's row is the
            // other one's, or the same file in another spelling.
            {
                const auto p = EngineUpdatePlanner::plan(inputOf(
                    inOrder(row("rekordbox", "1", there, 5, {{"Peak", 1, 7}}), row("rekordbox", "2", gone, 2)),
                    {row("engine", "10", gone, 2)}, std::nullopt, peak));
                const auto adds = addTo(p);
                require(std::none_of(adds.begin(), adds.end(), [](const MembershipEdit &m) { return m.header.checkedByDefault; }),
                        "nothing ticks Engine's row into the playlist: it may be the other track's" + at);
                const auto asked = std::find_if(p.conflicts.begin(), p.conflicts.end(), [](const EngineUpdateConflict &c) {
                    return c.header.key.rfind("member:7:", 0) == 0;
                });
                require(asked != p.conflicts.end() && !asked->header.checkedByDefault && asked->rekordboxChoice.empty()
                            && asked->engineChoice.empty(),
                        "the playlist's add is asked about, nothing to tick" + at);
                const std::string &why = asked->header.reasonText;
                require(why.find("cannot tell which of them") != std::string::npos && why.find("missing") != std::string::npos
                            && why.find("--") == std::string::npos && why.find("\xE2\x80\x94") == std::string::npos
                            && why.find("Rekordbox") == std::string::npos,
                        "and the row says why: " + why + at);
            }
            // The one without its file is in it, spelled as Engine's row:
            // that row is its own, and goes in as before.
            {
                const auto p = EngineUpdatePlanner::plan(inputOf(
                    inOrder(row("rekordbox", "2", gone, 2, {{"Peak", 1, 7}}), row("rekordbox", "1", there, 5)),
                    {row("engine", "10", gone, 2)}, std::nullopt, peak));
                const auto adds = addTo(p);
                require(adds.size() == 1 && adds[0].header.checkedByDefault, "Engine's own track's add is ticked" + at);
            }
        }
    }

    // g. The same two in rekordbox, Engine with only the row of the one
    // without its file, and no record (#490). Engine's row is paired with
    // rekordbox's row spelled as it, whichever rekordbox lists first, so no
    // rating, comment or cue of the track with its file goes onto it, nor
    // back from it. Where rekordbox has no row spelled as Engine's, nothing
    // is planned for the track, and a row says why.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        // Whether any edit, ticked or a conflict's choice, pairs rekordbox's
        // row `rId` with Engine's `eId`.
        const auto pairs = [](const EngineUpdateProposal &p, const std::string &rId, const std::string &eId) {
            const auto ofPair = [&](const Track &r, const Track &e) { return r.sourceId == rId && e.sourceId == eId; };
            const auto edit = [&](const EngineUpdateEdit &any) {
                if (const auto *m = std::get_if<MetadataEdit>(&any)) {
                    return ofPair(m->rekordbox, m->engine);
                }
                if (const auto *c = std::get_if<CueEdit>(&any)) {
                    return ofPair(c->plan.match.trackA, c->plan.match.trackB);
                }
                if (const auto *g = std::get_if<CueGridMoveEdit>(&any)) {
                    return ofPair(g->rekordbox, g->engine);
                }
                if (const auto *a = std::get_if<AnalysisEdit>(&any)) {
                    return ofPair(a->rekordbox, a->engine);
                }
                return false;
            };
            std::vector<EngineUpdateEdit> all;
            all.insert(all.end(), p.metadataToEngine.begin(), p.metadataToEngine.end());
            all.insert(all.end(), p.restoresToRekordbox.begin(), p.restoresToRekordbox.end());
            all.insert(all.end(), p.cuesToEngine.begin(), p.cuesToEngine.end());
            all.insert(all.end(), p.cuesToRekordbox.begin(), p.cuesToRekordbox.end());
            all.insert(all.end(), p.cueMovesToEngine.begin(), p.cueMovesToEngine.end());
            for (const auto &c : p.conflicts) {
                all.insert(all.end(), c.rekordboxChoice.begin(), c.rekordboxChoice.end());
                all.insert(all.end(), c.engineChoice.begin(), c.engineChoice.end());
            }
            return std::any_of(all.begin(), all.end(), edit);
        };
        for (const bool listedFirst : {true, false}) {
            const std::string at = way + (listedFirst ? ", the one with its file listed first" : "");
            const Track withFile = row("rekordbox", "1", there, 5);
            const Track without = row("rekordbox", "2", gone, 2);
            const std::vector<Track> rekordbox =
                listedFirst ? std::vector<Track>{withFile, without} : std::vector<Track>{without, withFile};
            Track engineRow = row("engine", "10", gone, 0);
            engineRow.comment.clear();
            engineRow.cues.clear();
            const auto p = EngineUpdatePlanner::plan(inputOf(rekordbox, {engineRow}));
            require(!pairs(p, "1", "10"), "nothing of the track with its file goes onto Engine's other row, or back" + at);
            require(pairs(p, "2", "10"), "Engine's row is the one spelled as it" + at);
        }
        // rekordbox's second is spelled as Engine's row but in capitals: a
        // difference in capitals alone is one file on a stick, so that is
        // the track Engine's row is (round 3, N2).
        const std::string otherSpelling = there == Composed ? "Contents/CAFE\xCC\x81.mp3" : Capitals;
        {
            Track engineRow = row("engine", "10", gone, 0);
            engineRow.comment.clear();
            engineRow.cues.clear();
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 5), row("rekordbox", "2", otherSpelling, 2)}, {engineRow}));
            require(!pairs(p, "1", "10") && pairs(p, "2", "10"), "Engine's row is the one of its accents" + way);
        }
        // Two of rekordbox's rows have Engine's row's accents, in other
        // capitals: it may be either's, nothing is planned for it, and a
        // row says why.
        {
            const std::string inSmall = there == Composed ? "Contents/cafe\xCC\x81.mp3" : "Contents/caf\xC3\xA9.mp3";
            Track engineRow = row("engine", "10", gone, 0);
            engineRow.comment.clear();
            engineRow.cues.clear();
            const auto p = EngineUpdatePlanner::plan(inputOf(
                {row("rekordbox", "1", there, 5), row("rekordbox", "2", otherSpelling, 2), row("rekordbox", "3", inSmall, 3)},
                {engineRow}));
            require(!pairs(p, "1", "10") && !pairs(p, "2", "10") && !pairs(p, "3", "10"),
                    "no rekordbox row is paired with Engine's" + way);
            const auto said = std::find_if(p.conflicts.begin(), p.conflicts.end(), [](const EngineUpdateConflict &c) {
                return c.header.reason == EngineUpdateReason::FilesNotTold && c.header.key.rfind("track:", 0) == 0;
            });
            require(said != p.conflicts.end() && said->rekordboxChoice.empty() && said->engineChoice.empty()
                        && said->header.reasonText.find("cannot tell which of them") != std::string::npos
                        && said->header.reasonText.find("remove that track in rekordbox") != std::string::npos,
                    "and the row says why" + way);
        }
    }

    // h. The answers put no such row in either (#488): rekordbox's two
    // playlists of one path, and a new playlist in a folder Engine took
    // away, each holding the track with its file, Engine only the other's
    // row. The answer leaves the track out, and a row says why.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        const auto addsInto = [](const EngineUpdateProposal &p, const std::string &path) {
            std::vector<EngineUpdateEdit> all(p.membership.begin(), p.membership.end());
            for (const auto &c : p.conflicts) {
                all.insert(all.end(), c.rekordboxChoice.begin(), c.rekordboxChoice.end());
                all.insert(all.end(), c.engineChoice.begin(), c.engineChoice.end());
            }
            return std::count_if(all.begin(), all.end(), [&](const EngineUpdateEdit &edit) {
                const auto *m = std::get_if<MembershipEdit>(&edit);
                return m && m->kind == MembershipEdit::Kind::Add && m->playlistPath == path;
            });
        };
        const auto saysWhy = [](const EngineUpdateProposal &p, const std::string &prefix) {
            return std::any_of(p.conflicts.begin(), p.conflicts.end(), [&](const EngineUpdateConflict &c) {
                return c.header.key.rfind(prefix, 0) == 0 && c.header.reason == EngineUpdateReason::FilesNotTold
                    && c.rekordboxChoice.empty() && c.engineChoice.empty()
                    && c.header.reasonText.find("cannot tell which of them") != std::string::npos
                    && c.header.reasonText.find("remove that track in rekordbox") != std::string::npos;
            });
        };
        Track engineRow = row("engine", "10", gone, 2);
        // Two playlists "Peak" in rekordbox, no record.
        {
            PlaylistInfo first{"Peak", false, 7};
            PlaylistInfo second{"Peak", false, 8};
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 2, {{"Peak", 1, 7}}), row("rekordbox", "2", gone, 2),
                         row("rekordbox", "3", Alone, 3, {{"Peak", 1, 8}})},
                        {engineRow, row("engine", "12", Alone, 3)}, std::nullopt, {first, second},
                        std::vector<EnginePlaylistInfo>{}));
            require(addsInto(p, "Peak") == 1, "the shared path's answer puts in only the track Engine's row is" + way);
            require(saysWhy(p, "member:7:"), "and says why the other is left out" + way);
        }
        // A new playlist in a recorded folder Engine no longer has.
        {
            RekordboxBaseline record = recordOf({Alone}, 3);
            BaselinePlaylist folder;
            folder.id = 5;
            folder.folder = true;
            folder.path = "Set";
            record.playlists.push_back(folder);
            PlaylistInfo set{"Set", true, 5};
            PlaylistInfo peak{"Set/Peak", false, 7, 5};
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 2, {{"Set/Peak", 1, 7}}), row("rekordbox", "2", gone, 2),
                         row("rekordbox", "3", Alone, 3, {{"Set/Peak", 2, 7}})},
                        {engineRow, row("engine", "12", Alone, 3)}, record, {set, peak},
                        std::vector<EnginePlaylistInfo>{}));
            require(addsInto(p, "Set/Peak") == 1, "the new playlist's answer puts in only the track Engine's row is" + way);
            require(saysWhy(p, "member:7:"), "and says why the other is left out" + way);
        }
    }

    // j. Engine has neither row (#488 round 3, M1): the track it gets is the
    // one whose file is there, in either list order, and a playlist holding
    // only the other is not given it, by the plain add or an answer. One
    // entry spelled as Engine's row among two goes in (N1); a row differing
    // in capitals alone is the track of its accents (N2); both playlists
    // holding the key, rekordbox's by the one and Engine's by the other, the
    // member is not recorded as in (S3).
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        const auto addsInto = [](const EngineUpdateProposal &p, const std::string &path) {
            std::vector<EngineUpdateEdit> all(p.membership.begin(), p.membership.end());
            for (const auto &c : p.conflicts) {
                all.insert(all.end(), c.rekordboxChoice.begin(), c.rekordboxChoice.end());
                all.insert(all.end(), c.engineChoice.begin(), c.engineChoice.end());
            }
            return std::count_if(all.begin(), all.end(), [&](const EngineUpdateEdit &edit) {
                const auto *m = std::get_if<MembershipEdit>(&edit);
                return m && m->kind == MembershipEdit::Kind::Add && m->playlistPath == path;
            });
        };
        const auto saysWhy = [](const EngineUpdateProposal &p, const std::string &prefix) {
            return std::any_of(p.conflicts.begin(), p.conflicts.end(), [&](const EngineUpdateConflict &c) {
                return c.header.key.rfind(prefix, 0) == 0 && c.header.reason == EngineUpdateReason::FilesNotTold
                    && c.header.reasonText.find("cannot tell which of them") != std::string::npos;
            });
        };
        const auto addsTheOneThere = [&](const EngineUpdateProposal &p) {
            const std::string file = pathToUtf8(stickRoot() / pathFromUtf8(there));
            return p.tracksToAdd.size() == 1 && p.tracksToAdd.front().rekordbox.filePath == file;
        };
        for (const bool thereFirst : {true, false}) {
            const std::string order = thereFirst ? ", the one with its file listed first" : ", the one without listed first";
            const Track withFile = row("rekordbox", "1", there, 4);
            const Track withoutFile = row("rekordbox", "2", gone, 2, {{"Peak", 1, 7}});
            const std::vector<Track> rekordbox = thereFirst ? std::vector<Track>{withFile, withoutFile}
                                                            : std::vector<Track>{withoutFile, withFile};
            PlaylistInfo peak{"Peak", false, 7};
            {
                // Engine's "Peak" is there, empty: the plain add.
                const auto p = EngineUpdatePlanner::plan(inputOf(rekordbox, {}, std::nullopt, {peak}));
                require(addsTheOneThere(p), "Engine gets the track whose file is there" + way + order);
                require(addsInto(p, "Peak") == 0, "and not in the playlist that holds only the other" + way + order);
                require(saysWhy(p, "member:7:"), "and a row says why" + way + order);
            }
            {
                // Engine has no "Peak": the answer that creates it.
                const auto p = EngineUpdatePlanner::plan(
                    inputOf(rekordbox, {}, std::nullopt, {peak}, std::vector<EnginePlaylistInfo>{}));
                require(addsTheOneThere(p), "the answer: Engine gets the track whose file is there" + way + order);
                require(addsInto(p, "Peak") == 0, "the answer puts it in no playlist holding only the other" + way + order);
                require(saysWhy(p, "member:7:"), "the answer: a row says why" + way + order);
            }
        }
        {
            // N1: "Peak" holds both, Engine's row is the one with its file.
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 4, {{"Peak", 1, 7}}), row("rekordbox", "2", gone, 2, {{"Peak", 2, 7}})},
                        {row("engine", "10", there, 4)}, std::nullopt, {PlaylistInfo{"Peak", false, 7}}));
            require(addsInto(p, "Peak") == 1 && !saysWhy(p, "member:7:"),
                    "both in the playlist, Engine's row the one of them: it goes in" + way);
        }
        {
            // N2: Engine's row spelled as the one without its file, but in
            // capitals: that track's, nothing of the other's goes onto it.
            const std::string inCapitals = gone == Composed ? "Contents/CAF\xC3\x89.mp3" : "Contents/CAFE\xCC\x81.mp3";
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 4), row("rekordbox", "2", gone, 2)},
                        {row("engine", "10", inCapitals, 2)}));
            require(!saysWhy(p, "track:"), "a row in capitals alone is the track of its accents" + way);
            require(std::none_of(p.metadataToEngine.begin(), p.metadataToEngine.end(),
                                 [](const MetadataEdit &m) { return m.rekordbox.sourceId == "1"; }),
                    "and nothing of the other goes onto it" + way);
        }
        {
            // S3: rekordbox's "Peak" holds the one with its file, Engine's
            // holds its only row, the other's.
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 2, {{"Peak", 1, 7}}), row("rekordbox", "2", gone, 2)},
                        {row("engine", "10", gone, 2, {{"Peak", 1, 0}})}, std::nullopt, {PlaylistInfo{"Peak", false, 7}}));
            const std::string member = memberItemKey(7, application::normalizedPathKey(there));
            require(std::find(p.declinedSuppressed.begin(), p.declinedSuppressed.end(), member) != p.declinedSuppressed.end(),
                    "both hold the key, by the two tracks: not recorded as in" + way);
        }
    }

    // k. One of the two was deleted in Seabass and rekordbox exported it
    // again. With Engine's row of the other there is nothing to offer.
    // Without, Engine gets the one whose file is there: it is not surely the
    // deleted one, so it is asked, unticked. A new playlist of a deleted
    // track and one that Seabass refuses would be empty: unticked too.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one was deleted)" : " (the decomposed one was deleted)";
        putFiles({there, Alone});
        const DeletedTrack deleted{"2001-12-25", "Artist", "Title of 2", 200.0, gone};
        const std::vector<Track> rekordbox{row("rekordbox", "1", there, 2), row("rekordbox", "2", gone, 2)};
        {
            const auto p = EngineUpdatePlanner::plan(
                inputOf(rekordbox, {row("engine", "10", there, 2)}, std::nullopt, {}, std::nullopt, {deleted}));
            require(p.tracksToAdd.empty(), "Engine has the other: nothing is offered" + way);
        }
        {
            const auto p = EngineUpdatePlanner::plan(inputOf(rekordbox, {}, std::nullopt, {}, std::nullopt, {deleted}));
            require(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].rekordbox.sourceId == "1",
                    "Engine has neither: the one with its file is offered" + way);
            const auto &header = p.tracksToAdd[0].header;
            require(!header.checkedByDefault && header.reason == EngineUpdateReason::DeletedBefore
                        && header.reasonText.find("cannot tell whether") != std::string::npos,
                    "unticked, as one that may be the deleted one: " + header.reasonText + way);
        }
        {
            const DeletedTrack alone{"2001-12-25", "Artist", "Title of 3", 200.0, Alone};
            const auto p = EngineUpdatePlanner::plan(
                inputOf({row("rekordbox", "1", there, 2, {{"Peak", 1, 7}}), row("rekordbox", "2", gone, 2),
                         row("rekordbox", "3", Alone, 3, {{"Peak", 2, 7}})},
                        {row("engine", "10", gone, 2)}, std::nullopt, {PlaylistInfo{"Peak", false, 7}},
                        std::vector<EnginePlaylistInfo>{}, {alone}));
            require(std::any_of(p.conflicts.begin(), p.conflicts.end(),
                                [](const EngineUpdateConflict &c) {
                                    return c.header.key.rfind("member:7:", 0) == 0
                                        && c.header.reason == EngineUpdateReason::FilesNotTold;
                                }),
                    "precondition: the playlist holds one that is refused" + way);
            require(p.playlistsToCreate.size() == 1 && !p.playlistsToCreate[0].header.checkedByDefault
                        && p.playlistsToCreate[0].header.forDeletedTrack,
                    "a playlist of a deleted and a refused track is unticked" + way);
        }
    }

    // i. What takes the first rekordbox row of a key takes the one Engine's
    // row is (#490): the record the save makes from rekordbox's side
    // (baselineFrom) holds the track without its file, listed second. And
    // two tracks only OneLibrary lists count: rekordbox's one row is not
    // paired with Engine's row of the other, nothing crosses, a row says so.
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        const auto factsOf = [](const std::vector<Track> &engine) {
            application::EngineUpdateStickFacts facts;
            facts.stickRoot = pathToUtf8(stickRoot());
            facts.currentSequence = 6;
            for (const Track &track : engine) {
                facts.enginePdbImportKey[track.sourceId] = 0;
            }
            facts.fileExists = application::fileExistsUnder(facts.stickRoot);
            return facts;
        };
        {
            std::vector<Track> rekordbox{row("rekordbox", "1", there, 5), row("rekordbox", "2", gone, 2)};
            const std::vector<Track> engine{row("engine", "10", gone, 0)};
            application::EngineUpdateStickFacts facts = factsOf(engine);
            application::foldEngineUpdateTracksChildren(rekordbox, facts);
            application::settleEngineUpdateTrackKeys(rekordbox, engine, facts);
            application::settleEngineUpdateTwinRows(rekordbox, engine, facts);
            const auto keyOf = application::trackKeyFunction(facts.trackKeys);
            const RekordboxBaseline record = baselineFrom(
                rekordbox, {}, 6, [](const std::string &p) { return application::stickRelativePathOf(p, pathToUtf8(stickRoot())); },
                keyOf);
            const BaselineTrack *track = record.findTrack(keyOf(gone));
            require(track && track->stickRelativePath == gone && track->rating == std::optional<int>(2),
                    "the record holds the track Engine's row is" + way);
        }
        {
            const std::vector<Track> engine{row("engine", "10", gone, 0)};
            application::EngineUpdateStickFacts facts = factsOf(engine);
            facts.oneLibraryFiles = {pathToUtf8(stickRoot() / pathFromUtf8(there)), pathToUtf8(stickRoot() / pathFromUtf8(gone))};
            const auto p = EngineUpdatePlanner::plan(
                application::buildEngineUpdateInput({row("rekordbox", "1", there, 5)}, engine, std::move(facts)));
            require(p.metadataToEngine.empty() && p.cuesToEngine.empty() && p.restoresToRekordbox.empty()
                        && p.cuesToRekordbox.empty(),
                    "two tracks only OneLibrary lists: nothing crosses" + way);
            require(std::any_of(p.conflicts.begin(), p.conflicts.end(),
                                [](const EngineUpdateConflict &c) {
                                    return c.header.reason == EngineUpdateReason::FilesNotTold
                                        && c.header.key.rfind("track:", 0) == 0;
                                }),
                    "and a row says so" + way);
        }
    }

    // k. OneLibrary is read only where a rekordbox row and an Engine row of
    // one key write an accent otherwise (round 3, S4); unreadable, such a
    // key is not told, and nothing crosses (S2).
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Alone});
        int reads = 0;
        const auto factsWith = [&](const std::vector<Track> &engine, bool readable) {
            application::EngineUpdateStickFacts facts;
            facts.stickRoot = pathToUtf8(stickRoot());
            facts.currentSequence = 6;
            for (const Track &track : engine) {
                facts.enginePdbImportKey[track.sourceId] = 0;
            }
            facts.fileExists = application::fileExistsUnder(facts.stickRoot);
            facts.readOneLibraryFiles = [&reads, readable, there = there, gone = gone]() -> std::vector<std::string> {
                ++reads;
                if (!readable) {
                    throw std::runtime_error("unreadable");
                }
                return {pathToUtf8(stickRoot() / pathFromUtf8(there)), pathToUtf8(stickRoot() / pathFromUtf8(gone))};
            };
            return facts;
        };
        {
            // Spelled alike in both: never read.
            const std::vector<Track> engine{row("engine", "10", there, 0)};
            const auto p = EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
                {row("rekordbox", "1", there, 5)}, engine, factsWith(engine, true)));
            require(reads == 0, "OneLibrary is not read where rekordbox and Engine spell a name alike" + way);
        }
        {
            // Written otherwise: read, and what it shows counts.
            const std::vector<Track> engine{row("engine", "10", gone, 0)};
            const auto p = EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
                {row("rekordbox", "1", there, 5)}, engine, factsWith(engine, true)));
            require(reads == 1, "OneLibrary is read where they write an accent otherwise" + way);
            require(p.metadataToEngine.empty() && p.cuesToEngine.empty() && p.restoresToRekordbox.empty(),
                    "what it shows counts: nothing crosses" + way);
        }
        {
            // Unreadable: not told, nothing crosses, a row says so.
            reads = 0;
            const std::vector<Track> engine{row("engine", "10", gone, 0)};
            application::EngineUpdateStickFacts facts = factsWith(engine, false);
            const auto p = EngineUpdatePlanner::plan(
                application::buildEngineUpdateInput({row("rekordbox", "1", there, 5)}, engine, std::move(facts)));
            require(reads == 1, "an unreadable OneLibrary is asked once" + way);
            require(p.metadataToEngine.empty() && p.cuesToEngine.empty() && p.restoresToRekordbox.empty()
                        && p.cuesToRekordbox.empty(),
                    "OneLibrary unread: nothing crosses where the accent is written otherwise" + way);
            require(std::any_of(p.conflicts.begin(), p.conflicts.end(),
                                [](const EngineUpdateConflict &c) {
                                    return c.header.reason == EngineUpdateReason::FilesNotTold
                                        && c.header.key.rfind("track:", 0) == 0;
                                }),
                    "and a row says so" + way);
            // Round 4, S3: and says what is so. Nothing tells of two tracks.
            require(says(p, "OneLibrary on this stick could not be read") && !says(p, "lists two tracks")
                        && !says(p, "copy the missing file back"),
                    "the row says OneLibrary could not be read, not that the stick lists two tracks" + way);
        }
        {
            // The same in a playlist: rekordbox's "Peak" holds the track,
            // Engine's does not hold its row. Nothing says the stick lists
            // two tracks.
            const std::vector<Track> engine{row("engine", "10", gone, 0)};
            application::EngineUpdateStickFacts facts = factsWith(engine, false);
            facts.rekordboxPlaylists = {PlaylistInfo{"Peak", false, 7}};
            facts.enginePlaylists = {{"Peak", false, 1}};
            const auto p = EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
                {row("rekordbox", "1", there, 5, {{"Peak", 1, 7}})}, engine, std::move(facts)));
            require(says(p, "OneLibrary on this stick could not be read") && !says(p, "lists two tracks")
                        && !says(p, "copy the missing file back"),
                    "OneLibrary unread: no row of a playlist says the stick lists two tracks" + way);
        }
    }

    // l. Engine has neither twin, but a third file of the gone one's title,
    // artist and length, paired with it by name (#488 round 4, M1). Its row
    // is another key's, so it is no twin's spelling: in either list order
    // no rating, comment or cue goes onto it or comes back from it, and no
    // playlist of rekordbox's gets it as the track that plays.
    const std::string Third = "Contents/Cafe.mp3";
    for (const auto &[gone, there] : {std::pair(Composed, Decomposed), std::pair(Decomposed, Composed)}) {
        const std::string way = gone == Composed ? " (the composed one is gone)" : " (the decomposed one is gone)";
        putFiles({there, Third, Alone});
        for (const bool thereFirst : {true, false}) {
            const std::string order = thereFirst ? ", the one with its file listed first" : ", the one without listed first";
            const Track withFile = row("rekordbox", "1", there, 4, {{"Peak", 1, 7}});
            Track withoutFile = row("rekordbox", "2", gone, 2);
            withoutFile.fileSizeBytes = 0;  // its file is gone: matchTracks pairs it by name
            Track third = row("engine", "30", Third, 1);
            third.title = withoutFile.title;
            third.comment = "comment of the third file";
            const std::vector<Track> rekordbox = thereFirst ? std::vector<Track>{withFile, withoutFile}
                                                            : std::vector<Track>{withoutFile, withFile};
            const auto p = EngineUpdatePlanner::plan(
                inputOf(rekordbox, {third}, std::nullopt, {PlaylistInfo{"Peak", false, 7}}));
            require(std::none_of(p.metadataToEngine.begin(), p.metadataToEngine.end(),
                                 [](const MetadataEdit &m) { return m.engine.sourceId == "30"; }),
                    "a third file's row gets no rating or comment of the twins" + way + order);
            require(p.cuesToEngine.empty() && p.cueMovesToEngine.empty() && p.cuesToRekordbox.empty()
                        && p.restoresToRekordbox.empty(),
                    "and no cue goes onto it or comes back from it" + way + order);
            require(std::none_of(p.conflicts.begin(), p.conflicts.end(),
                                 [](const EngineUpdateConflict &c) {
                                     const auto item = parseItemKey(c.header.key);
                                     return item
                                         && (item->kind == ItemKey::Kind::Rating || item->kind == ItemKey::Kind::Comment
                                             || item->kind == ItemKey::Kind::HotCue || item->kind == ItemKey::Kind::MemoryCue
                                             || item->kind == ItemKey::Kind::MemoryLoop);
                                 }),
                    "and no question offers a value between it and the twins" + way + order);
            const auto addsIntoPeak = [&p]() {
                std::vector<EngineUpdateEdit> all(p.membership.begin(), p.membership.end());
                for (const auto &c : p.conflicts) {
                    all.insert(all.end(), c.rekordboxChoice.begin(), c.rekordboxChoice.end());
                    all.insert(all.end(), c.engineChoice.begin(), c.engineChoice.end());
                }
                return std::count_if(all.begin(), all.end(), [](const EngineUpdateEdit &edit) {
                    const auto *m = std::get_if<MembershipEdit>(&edit);
                    return m && m->kind == MembershipEdit::Kind::Add && m->playlistPath == "Peak";
                });
            };
            require(addsIntoPeak() == 0, "and it goes into no playlist as the twin that plays" + way + order);
        }
    }

    // A path spelled the same everywhere costs no look at the stick, also
    // beside another file of its key.
    putFiles({Composed, Decomposed, Alone});
    {
        int listed = 0;
        infrastructure::paths::setFolderListingRuleForTesting([&listed](const fs::path &, std::set<std::string> &) { ++listed; });
        const auto same = EngineUpdatePlanner::plan(inputOf({row("rekordbox", "1", Composed, 5), row("rekordbox", "3", Alone, 3)},
                                                            {row("engine", "10", Composed, 5), row("engine", "12", Alone, 3)},
                                                            recordOf({Composed, Alone}, 5)));
        infrastructure::paths::setFolderListingRuleForTesting({});
        require(listed == 0, "nothing is asked where every path has one spelling");
        require(same.tracksToAdd.empty() && same.tracksToRemove.empty(), "and nothing is to do for them");
    }

    // The genres of the record's companion (#368), by each file's exact
    // path under the plain key, as every companion before #474 has them.
    // Each twin plans against its own recorded genre, found there although
    // the twins now have keys of their own, and never against the other's;
    // where the stick cannot tell them apart, no genre and no tick.
    putFiles({Composed, Decomposed, Alone});
    {
        using Genres = std::map<std::pair<std::string, std::string>, std::string>;
        const std::string plain = application::normalizedPathKey(Composed);
        const auto genred = [](Track t, const std::string &genre) {
            t.genre = genre;
            return t;
        };
        const auto planWith = [](const std::vector<Track> &rekordbox, const std::vector<Track> &engine,
                                 RekordboxBaseline record, Genres genres) {
            application::EngineUpdateStickFacts facts;
            facts.stickRoot = pathToUtf8(stickRoot());
            facts.currentSequence = 6;
            record.authorUnknown = false;
            facts.baseline = std::move(record);
            for (const Track &track : engine) {
                facts.enginePdbImportKey[track.sourceId] = 0;
            }
            facts.fileExists = application::fileExistsUnder(facts.stickRoot);
            facts.genresRecorded = true;
            facts.recordedGenres = std::move(genres);
            return EngineUpdatePlanner::plan(application::buildEngineUpdateInput(rekordbox, engine, std::move(facts)));
        };
        const auto genreEdits = [](const EngineUpdateProposal &p) {
            std::vector<MetadataEdit> edits;
            for (const MetadataEdit &m : p.metadataToEngine) {
                if (m.field == MetadataEdit::Field::Genre) {
                    edits.push_back(m);
                }
            }
            return edits;
        };
        const auto genreAsked = [](const EngineUpdateProposal &p) {
            return std::any_of(p.conflicts.begin(), p.conflicts.end(), [](const EngineUpdateConflict &c) {
                return isGenreItemKey(c.header.key);
            });
        };
        const auto genreKept = [](const EngineUpdateProposal &p) {
            return std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(),
                               [](const EngineOwnItem &k) { return isGenreItemKey(k.header.key); });
        };
        const Track r1 = genred(row("rekordbox", "1", Composed, 1), "Deep");
        const Track r2 = genred(row("rekordbox", "2", Decomposed, 1), "Techno");
        const Track e1 = genred(row("engine", "10", Composed, 1), "House");
        const Track e2 = genred(row("engine", "11", Decomposed, 1), "Techno");
        const RekordboxBaseline both = recordOf({Composed, Decomposed}, 1);

        // rekordbox changed the composed one's genre since the record.
        const auto changed = planWith({r1, r2}, {e1, e2}, both, {{{plain, Composed}, "House"}, {{plain, Decomposed}, "Techno"}});
        const auto edits = genreEdits(changed);
        require(edits.size() == 1 && edits[0].engine.sourceId == "10" && edits[0].genre == "Deep"
                    && edits[0].header.checkedByDefault && !genreAsked(changed),
                "a twin's genre is planned against its own recorded one, under the plain key of an older companion");

        // Only the other twin has a recorded genre, the one rekordbox has
        // now: the composed one is not recorded, so it is asked, unticked.
        const auto other = planWith({r1, r2}, {e1, e2}, both, {{{plain, Decomposed}, "Deep"}});
        require(genreEdits(other).empty() && !genreKept(other) && genreAsked(other)
                    && std::none_of(other.conflicts.begin(), other.conflicts.end(),
                                    [](const EngineUpdateConflict &c) { return c.header.checkedByDefault; }),
                "a twin never takes the other's recorded genre");

        // The stick cannot tell: no genre at all, nothing ticked.
        const auto unsure = planWith({genred(row("rekordbox", "1", Composed, 1), "Deep")},
                                     {genred(row("engine", "10", Capitals, 1), "House")}, recordOf({Composed}, 1),
                                     {{{plain, Composed}, "House"}});
        require(genreEdits(unsure).empty() && !genreKept(unsure) && nothingTicked(unsure)
                    && std::none_of(unsure.conflicts.begin(), unsure.conflicts.end(),
                                    [](const EngineUpdateConflict &c) {
                                        return isGenreItemKey(c.header.key) || c.header.key == UnrecordedGenresItemKey;
                                    }),
                "twins the stick cannot tell apart get no genre and no tick");
    }
    fs::remove_all(stickRoot());

    std::cout << "sync_twin_files_test: all cases passed\n";
    return 0;
}
