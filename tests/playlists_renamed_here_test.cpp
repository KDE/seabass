// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #562: a playlist renamed or moved in Seabass, and then an export from
// rekordbox, whose own collection still has it as it was. The record notes
// where rekordbox had it, so a Sync does not take the old name for a rename
// made in rekordbox. #571: the same for the order of its tracks. Through a Seabass save, exports and Syncs, each planned
// and recorded as the page does it, over a small model of Engine.

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/playlists_renamed_here.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"

using namespace seabass::domain;

namespace
{

int failed = 0;

void expect(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failed;
    }
}

struct List
{
    std::uint32_t id;
    std::uint32_t parent;
    std::string title;
    std::vector<std::string> members;
    bool folder = false;
};
using Lists = std::vector<List>;

const List *find(const Lists &lists, std::uint32_t id)
{
    const auto at = std::find_if(lists.begin(), lists.end(), [&](const List &list) { return list.id == id; });
    return at == lists.end() ? nullptr : &*at;
}

std::vector<std::string> titlesOf(const Lists &lists, const List &list)
{
    const List *parent = find(lists, list.parent);
    std::vector<std::string> titles = parent ? titlesOf(lists, *parent) : std::vector<std::string>();
    titles.push_back(list.title);
    return titles;
}

std::string joined(const std::vector<std::string> &titles)
{
    std::string path;
    for (const auto &title : titles) {
        path += (path.empty() ? "" : "/") + title;
    }
    return path;
}

struct Node
{
    bool folder = false;
    std::vector<std::string> members;

    bool operator==(const Node &) const = default;
};
using Engine = std::map<std::string, Node>;  // by path; no title here holds a "/"

Engine engineOf(const Lists &lists)
{
    Engine out;
    for (const List &list : lists) {
        out[joined(titlesOf(lists, list))] = {list.folder, list.members};
    }
    return out;
}

const std::string Root = "/stick/";
const std::vector<std::string> AllTracks = {"a.mp3", "b.mp3", "c.mp3", "d.mp3", "e.mp3", "f.mp3"};

std::string relativeOf(const std::string &path)
{
    return path.starts_with(Root) ? path.substr(Root.size()) : path;
}

std::string keyOf(const std::string &path)
{
    return path;
}

std::vector<Track> tracks(const std::string &format)
{
    std::vector<Track> out;
    for (std::size_t i = 0; i < AllTracks.size(); ++i) {
        Track track;
        track.format = format;
        track.sourceId = std::to_string(i + 1);
        track.filePath = Root + AllTracks[i];
        track.filename = AllTracks[i];
        track.title = AllTracks[i];
        track.artist = "Artist";
        track.durationSeconds = 200.0;
        track.fileSizeBytes = 1000;
        out.push_back(track);
    }
    return out;
}

void putIn(std::vector<Track> &tracks, const std::vector<std::string> &members, const std::string &path, std::uint32_t id)
{
    for (std::size_t at = 0; at < members.size(); ++at) {
        for (Track &track : tracks) {
            if (track.filename == members[at]) {
                PlaylistMembership membership;
                membership.name = path;
                membership.position = static_cast<int>(at);
                membership.playlistId = id;
                track.playlists.push_back(membership);
            }
        }
    }
}

struct Export
{
    std::vector<Track> tracks;
    std::vector<PlaylistInfo> playlists;
};

Export exportOf(const Lists &lists)
{
    Export out{tracks("rekordbox"), {}};
    for (const List &list : lists) {
        PlaylistInfo info;
        info.titles = titlesOf(lists, list);
        info.path = joined(info.titles);
        info.name = list.title;
        info.folder = list.folder;
        info.id = list.id;
        info.parentId = list.parent;
        out.playlists.push_back(info);
        putIn(out.tracks, list.members, info.path, list.id);
    }
    return out;
}

RekordboxBaseline read(const Lists &lists, std::uint64_t sequence)
{
    const Export from = exportOf(lists);
    RekordboxBaseline out = baselineFrom(from.tracks, from.playlists, sequence, relativeOf, keyOf);
    out.marksOwnAdditions = true;
    return out;
}

EngineUpdateProposal planOf(const Lists &rekordbox, const Engine &engine, const RekordboxBaseline &record,
                            std::uint64_t sequence)
{
    EngineUpdateInput in;
    const Export from = exportOf(rekordbox);
    in.rekordbox = from.tracks;
    in.rekordboxPlaylists = from.playlists;
    in.engine = tracks("engine");
    std::int64_t id = 100;
    for (const auto &[path, node] : engine) {
        EnginePlaylistInfo info;
        info.path = path;
        info.folder = node.folder;
        info.id = ++id;
        for (std::size_t from = 0; from <= path.size();) {
            const std::size_t to = std::min(path.find('/', from), path.size());
            info.titles.push_back(path.substr(from, to - from));
            from = to + 1;
        }
        info.hasChildren = std::any_of(engine.begin(), engine.end(),
                                       [&](const auto &other) { return other.first.starts_with(path + "/"); });
        in.enginePlaylists.push_back(info);
        putIn(in.engine, node.members, path, static_cast<std::uint32_t>(info.id));
    }
    in.baseline = record;
    in.currentSequence = sequence;
    in.stickRelativeOf = relativeOf;
    in.pathKeyOf = keyOf;
    in.fileExists = [](const std::string &) { return true; };
    return EngineUpdatePlanner::plan(in);
}

// A save of Seabass's own that made `after` of `before` in both libraries. An
// export no Sync has seen leaves the record at its own number. `has`: what
// Engine has after it, where that is not `after`.
void save(RekordboxBaseline &record, const Lists &before, const Lists &after, std::uint64_t sequence,
          bool synced = true, const Engine *has = nullptr)
{
    const RekordboxBaseline was = read(before, sequence);
    const RekordboxBaseline now = read(after, sequence + 1);
    EngineAfterSave engine;
    for (const auto &track : now.tracks) {
        engine.tracks[track.pathKey] = {track.rating, track.comment, 1};
    }
    for (const auto &playlist : now.playlists) {
        const BaselinePlaylist *there = was.findPlaylistByPath(playlist.path);
        const bool put = !there || there->id != playlist.id;
        engine.playlists[playlist.path] = {playlist.folder, 1, has ? has->at(playlist.path).members : playlist.members, {},
                                           put};
    }
    adoptAgreed(record, was, now, engine);
    record.pdbSequence = synced ? sequence + 1 : record.pdbSequence;
}

struct Written
{
    std::set<std::string> offered;
    std::set<std::string> applied;
};

// The rows ticked by default, on Engine, and rekordbox's side of the
// questions in `answered`: as the page saves them.
Written applyTicked(const EngineUpdateProposal &p, Engine &engine, const std::set<std::string> &answered = {})
{
    Written out;
    out.offered.insert(p.declinedSuppressed.begin(), p.declinedSuppressed.end());
    std::set<std::string> open;
    const auto look = [&](const auto &rows) {
        for (const auto &row : rows) {
            out.offered.insert(row.header.key);
            if (row.header.conflict || !row.header.checkedByDefault) {
                open.insert(row.header.key);
            }
        }
    };
    look(p.playlistsToCreate);
    look(p.playlistsToRename);
    look(p.membership);
    look(p.playlistsToDelete);
    look(p.conflicts);
    look(p.engineOwnKept);
    for (const auto &conflict : p.conflicts) {
        out.offered.insert(conflict.heldWhileOpen.begin(), conflict.heldWhileOpen.end());
    }
    const auto each = [&](const auto &rows, const auto &write) {
        for (const auto &row : rows) {
            const auto &deps = row.header.dependsOn;
            if (open.contains(row.header.key)
                || std::any_of(deps.begin(), deps.end(), [&](const auto &dep) { return open.contains(dep); })) {
                continue;
            }
            write(row);
            out.applied.insert(row.header.key);
        }
    };
    const auto renameIt = [&](const PlaylistRename &rename) {
        assert(engine.contains(rename.fromPath) && !engine.contains(rename.toPath));
        Engine moved;
        for (const auto &[path, node] : engine) {
            const bool with = path == rename.fromPath || path.starts_with(rename.fromPath + "/");
            moved[with ? rename.toPath + path.substr(rename.fromPath.size()) : path] = node;
        }
        engine = moved;
    };
    each(p.playlistsToRename, renameIt);
    each(p.playlistsToCreate, [&](const PlaylistCreate &create) {
        expect(!engine.contains(create.path), "created twice: " + create.path);
        engine[create.path] = {create.folder, {}};
    });
    std::vector<MembershipEdit> edits;
    each(p.membership, [&](const MembershipEdit &edit) { edits.push_back(edit); });
    for (const auto &conflict : p.conflicts) {
        if (answered.contains(conflict.header.key)) {
            for (const auto &edit : conflict.rekordboxChoice) {
                if (const auto *rename = std::get_if<PlaylistRename>(&edit)) {
                    renameIt(*rename);
                } else {
                    edits.push_back(std::get<MembershipEdit>(edit));
                }
            }
            out.applied.insert(conflict.header.key);
        }
    }
    // Removes first, then the adds of a playlist each after its place; one
    // after a track that is not there goes last, as the writer has it.
    std::map<std::string, std::vector<MembershipEdit>> adds;
    for (const auto &edit : edits) {
        assert(engine.contains(edit.playlistPath));
        if (edit.kind == MembershipEdit::Kind::Remove) {
            std::erase(engine[edit.playlistPath].members, edit.pathKey);
        } else {
            adds[edit.playlistPath].push_back(edit);
        }
    }
    for (const auto &[path, list] : adds) {
        std::vector<std::pair<std::string, std::string>> places;
        for (const auto &edit : list) {
            places.emplace_back(edit.pathKey, edit.afterPathKey);
        }
        auto &members = engine[path].members;
        for (const std::size_t i : inOrderOfPlaces(places)) {
            const auto after = std::find(members.begin(), members.end(), places[i].second);
            members.insert(places[i].second.empty() ? members.begin()
                               : after == members.end() ? members.end()
                                                        : after + 1,
                           places[i].first);
        }
    }
    each(p.playlistsToDelete, [&](const PlaylistDelete &del) {
        std::erase_if(engine, [&](const auto &entry) {
            return entry.first == del.path || entry.first.starts_with(del.path + "/");
        });
    });
    return out;
}

// One Sync, planned, saved, recorded: with nothing answered, or the questions
// in `kept` with Engine's side and those in `theirs` with rekordbox's.
EngineUpdateProposal sync(RekordboxBaseline &record, const Lists &rekordbox, Engine &engine, std::uint64_t sequence,
                          const std::set<std::string> &kept = {}, const std::set<std::string> &theirs = {})
{
    const EngineUpdateProposal p = planOf(rekordbox, engine, record, sequence);
    std::map<std::string, std::set<std::string>> had;
    for (const auto &[path, node] : engine) {
        had[path].insert(node.members.begin(), node.members.end());
    }
    Written written = applyTicked(p, engine, theirs);
    written.applied.insert(p.namedBack.begin(), p.namedBack.end());
    std::map<std::string, std::string> declined;
    for (const auto &conflict : p.conflicts) {
        if (kept.contains(conflict.header.key)) {
            if (conflict.keepDeclines) {
                declined[conflict.header.key] = conflict.header.rekordboxState;
            } else {
                written.applied.insert(conflict.header.key);
            }
        }
    }
    const Export from = exportOf(rekordbox);
    RekordboxBaseline next = nextBaseline(&record, from.tracks, from.playlists, sequence, written.offered, written.applied,
                                          declined, relativeOf, keyOf);
    settleItemOrigins(next, &record, written.applied, written.offered, &had);
    record = next;
    return p;
}

std::string pathIn(const RekordboxBaseline &record, std::uint32_t id)
{
    const BaselinePlaylist *playlist = record.findPlaylist(id);
    return playlist ? playlist->path : "(none)";
}

std::string noted(const RekordboxBaseline &record, std::uint32_t id)
{
    const auto note = renamedHere(record, id);
    return note ? std::to_string(note->was.parentId) + " " + note->was.title : "(none)";
}

bool ticksARename(const EngineUpdateProposal &p)
{
    return std::any_of(p.playlistsToRename.begin(), p.playlistsToRename.end(),
                       [](const PlaylistRename &rename) { return rename.header.checkedByDefault; });
}

const Lists Old = {{12, 0, "Old", {"a.mp3", "b.mp3"}}, {20, 0, "Folder", {}, true}, {21, 20, "Inside", {"c.mp3"}}};

Lists with(Lists lists, std::uint32_t id, std::uint32_t parent, const std::string &title)
{
    for (List &list : lists) {
        if (list.id == id) {
            list.parent = parent;
            list.title = title;
        }
    }
    return lists;
}

void testTheNote()
{
    RekordboxBaseline record = read(Old, 10);
    const Lists renamed = with(Old, 12, 0, "New");
    save(record, Old, renamed, 10);
    expect(pathIn(record, 12) == "New" && noted(record, 12) == "0 Old", "a rename is noted: " + noted(record, 12));

    // Renamed again: what rekordbox has is still the first one.
    const Lists again = with(Old, 12, 0, "Newer");
    save(record, renamed, again, 11);
    expect(noted(record, 12) == "0 Old", "renamed twice, the first name: " + noted(record, 12));
    // A save about something else leaves it.
    Lists more = again;
    more.push_back({30, 0, "Another", {"d.mp3"}});
    save(record, again, more, 12);
    expect(noted(record, 12) == "0 Old", "after another save: " + noted(record, 12));
    // And back to what rekordbox has.
    save(record, more, with(more, 12, 0, "Old"), 13);
    expect(noted(record, 12) == "(none)", "renamed back: " + noted(record, 12));

    // Engine's alone renamed back, over an export with the old name.
    record = read(Old, 10);
    save(record, Old, renamed, 10);
    save(record, Old, Old, 20);
    expect(pathIn(record, 12) == "Old" && noted(record, 12) == "(none)", "Engine's back too: " + noted(record, 12));

    record = read(Old, 10);
    save(record, Old, with(Old, 20, 0, "Crate"), 10);
    expect(noted(record, 20) == "0 Folder" && noted(record, 21) == "(none)",
           "a folder's rename is its own: " + noted(record, 20) + ", " + noted(record, 21));
    record = read(Old, 10);
    save(record, Old, with(Old, 12, 20, "Old"), 10);
    expect(noted(record, 12) == "0 Old" && pathIn(record, 12) == "Folder/Old", "a move is noted: " + noted(record, 12));

    // Deleted in Seabass: gone with it.
    save(record, with(Old, 12, 20, "Old"), {Old[1], Old[2]}, 11);
    expect(noted(record, 12) == "(none)" && record.declined.empty(), "deleted: " + noted(record, 12));
}

// Seabass 1.0.7 and older have no notes. Their reader takes a declined line of a key and a
// text that are not empty; the planner looks a decline up under an item's own
// key, and what says who made what is taken for nothing where the key
// after "seabass:" names no item. A copy of those rules.
void testOlderSeabassSkipsTheNote()
{
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, with(Old, 12, 0, "New"), 10);
    expect(record.declined.size() == 1, "one line");
    for (const auto &[key, text] : record.declined) {
        expect(!key.empty() && !text.empty(), "the line has a key and a text");
        expect(!parseItemKey(key), "the key is no item's: " + key);
        expect(key.starts_with("seabass:") && !parseItemKey(key.substr(8)), "nor after its head: " + key);
        expect(isItemOriginKey(key), "it is no answer: " + key);
    }
}

void testNothingTicked()
{
    RekordboxBaseline record = read(Old, 10);
    const Lists renamed = with(Old, 12, 0, "New");
    save(record, Old, renamed, 10);
    Engine engine = engineOf(renamed);

    // Before rekordbox exports again export.pdb has Seabass's own name: that
    // is no word from rekordbox.
    sync(record, renamed, engine, 11);
    expect(noted(record, 12) == "0 Old", "a Sync of what Seabass wrote: " + noted(record, 12));

    // The export brings the old name back.
    for (int round = 1; round <= 2; ++round) {
        const auto p = sync(record, Old, engine, 20 + round);
        const std::string at = ", Sync " + std::to_string(round);
        expect(!ticksARename(p), "the old name is not ticked" + at);
        expect(engine.contains("New") && !engine.contains("Old"), "Engine keeps the new name" + at);
        expect(pathIn(record, 12) == "New" && noted(record, 12) == "0 Old",
               "so does the record" + at + ": " + pathIn(record, 12) + ", " + noted(record, 12));
    }

    // One name in both, by a number that is not Seabass's: still noted, as a
    // player raises it too.
    sync(record, renamed, engine, 30);
    expect(noted(record, 12) == "0 Old" && renamedHere(record, 12)->unsure, "one name in both: " + noted(record, 12));

    // rekordbox has a third name: a rename made there, offered and ticked.
    record = read(Old, 10);
    save(record, Old, renamed, 10);
    const auto third = sync(record, with(Old, 12, 0, "Third"), engine, 20);
    expect(ticksARename(third) && engine.contains("Third") && !engine.contains("New"), "a third name is taken");
    expect(noted(record, 12) == "(none)" && pathIn(record, 12) == "Third", "and recorded: " + noted(record, 12));
}

void testFolder()
{
    RekordboxBaseline record = read(Old, 10);
    const Lists renamed = with(Old, 20, 0, "Crate");
    save(record, Old, renamed, 10);
    Engine engine = engineOf(renamed);
    for (std::uint64_t sequence : {20, 21}) {
        const auto p = sync(record, Old, engine, sequence);
        expect(!ticksARename(p) && engine == engineOf(renamed), "a folder's old name is not ticked");
        expect(pathIn(record, 20) == "Crate" && pathIn(record, 21) == "Crate/Inside",
               "what is in the folder is recorded in it: " + pathIn(record, 21));
    }
}

// Moved into a folder that rekordbox then deleted: asked, not ticked.
void testNoPlaceForIt()
{
    const Lists moved = with(Old, 12, 20, "Old");
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, moved, 10);
    const auto p = planOf({Old[0]}, engineOf(moved), record, 20);
    const auto asked = std::find_if(p.conflicts.begin(), p.conflicts.end(),
                                    [](const EngineUpdateConflict &c) { return c.header.key == "playlist:12"; });
    expect(p.playlistsToRename.empty(), "no rename row");
    expect(asked != p.conflicts.end() && !asked->rekordboxSide.empty() && !asked->engineSide.empty()
               && asked->rekordboxChoice.size() == 1 && !asked->header.checkedByDefault,
           "a move back is asked");

    // Kept where it is: not asked again, and what rekordbox does to it comes.
    Engine engine = engineOf(moved);
    sync(record, {Old[0]}, engine, 20, {"playlist:12"});
    expect(pathIn(record, 12) == "Folder/Old" && noted(record, 12) == "0 Old", "kept: " + pathIn(record, 12));
    Lists more = {Old[0]};
    more[0].members = {"a.mp3", "b.mp3", "d.mp3"};
    for (const std::uint64_t sequence : {21, 22}) {
        const auto again = sync(record, more, engine, sequence);
        expect(again.conflicts.empty() && again.playlistsToRename.empty() && again.playlistsToDelete.empty()
                   && again.playlistsToCreate.empty() && again.membership.size() == (sequence == 21 ? 1 : 0),
               "kept: only the added track");
        expect(engine.contains("Folder/Old") && engine["Folder/Old"].members == more[0].members,
               "kept: the track is in Engine's");
    }
}

// Exported, and renamed here before any Sync: the record is behind, and only
// the note says that the new name in export.pdb is Seabass's.
void testRenamedBeforeTheSync()
{
    RekordboxBaseline record = read(Old, 10);
    const Lists renamed = with(Old, 12, 0, "New");
    save(record, Old, renamed, 20, false);
    save(record, renamed, renamed, 21, false);
    Engine engine = engineOf(renamed);
    sync(record, renamed, engine, 22);
    expect(noted(record, 12) == "0 Old", "exported, renamed, saved again, synced: " + noted(record, 12));
    expect(!ticksARename(sync(record, Old, engine, 30)) && engine.contains("New"), "and the old name is not ticked");
}

// The one question about the name of `id`, naming both, and nothing else.
void expectNameAsked(const EngineUpdateProposal &p, std::uint32_t id, const std::string &ours, const std::string &theirs,
                     const std::string &what)
{
    expect(p.playlistsToRename.empty() && p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.membership.empty()
               && p.engineOwnKept.empty(),
           what + ": nothing ticked");
    expect(p.conflicts.size() == 1 && p.conflicts[0].header.key == playlistItemKey(id)
               && !p.conflicts[0].header.checkedByDefault && p.conflicts[0].rekordboxChoice.size() == 1
               && p.conflicts[0].header.reasonText.find("\"" + ours + "\"") != std::string::npos
               && p.conflicts[0].header.reasonText.find("\"" + theirs + "\"") != std::string::npos,
           what + ": one question with both names");
}

// Both have the new name, and then rekordbox has another. Under 15 only a
// player raised export.pdb's number and rekordbox never had the new name;
// under 16 it was renamed there too, and then renamed back. The stick is the
// same either way, so it is asked.
void testNameAfterAPlayersVisit()
{
    const std::string key = "playlist:12";
    const Lists renamed = with(Old, 12, 0, "New");
    const Lists third = with(Old, 12, 0, "Third");
    for (const std::uint64_t visit : {15, 16}) {
        RekordboxBaseline record = read(Old, 10);
        save(record, Old, renamed, 10);
        Engine engine = engineOf(renamed);
        expect(sync(record, renamed, engine, visit).empty(), "one name in both: nothing to do");
        for (const std::uint64_t sequence : {20, 21}) {
            expectNameAsked(sync(record, Old, engine, sequence), 12, "New", "Old", "the old name again");
            expect(engine == engineOf(renamed) && pathIn(record, 12) == "New", "left open: Engine and the record keep theirs");
        }

        RekordboxBaseline given = record;
        Engine its = engine;
        sync(given, Old, its, 22, {}, {key});
        expect(its == engineOf(Old) && pathIn(given, 12) == "Old" && noted(given, 12) == "(none)", "rekordbox's name taken");
        expect(planOf(Old, its, given, 23).empty(), "and nothing is left");
        expect(ticksARename(planOf(third, its, given, 24)), "a rename after that is ticked as ever");

        // Kept: also with what rekordbox puts in, which arrives.
        sync(record, Old, engine, 22, {key});
        expect(planOf(Old, engine, record, 23).empty(), "kept: not asked again");
        Lists more = Old;
        more[0].members = {"a.mp3", "b.mp3", "d.mp3"};
        const auto added = sync(record, more, engine, 24);
        expect(added.conflicts.empty() && added.membership.size() == 1 && engine["New"].members == more[0].members,
               "kept: a track put in arrives");
        // Seen under the new name once more, the answer still holds.
        Lists again = more;
        again[0].title = "New";
        sync(record, again, engine, 25);
        expect(planOf(more, engine, record, 26).empty(), "kept: over a player's visit too");

        // A third name is asked about, and an answer goes for that one.
        Lists thirdMore = more;
        thirdMore[0].title = "Third";
        for (const std::uint64_t sequence : {30, 31}) {
            expectNameAsked(sync(record, thirdMore, engine, sequence), 12, "New", "Third", "a third name");
            expect(pathIn(record, 12) == "New" && engine.contains("New"), "a third name: Engine's stays");
        }
        sync(record, thirdMore, engine, 32, {key});
        expect(planOf(thirdMore, engine, record, 33).empty(), "kept over the third name");
        expectNameAsked(planOf(more, engine, record, 34), 12, "New", "Old", "and then the first one");
    }
}

// What rekordbox changes in the playlist waits while its name is asked about,
// which the question says, and comes after either answer.
void testTracksWaitForTheName()
{
    const std::string key = "playlist:12";
    const auto says = [](const EngineUpdateProposal &p) {
        return p.conflicts.size() == 1 && p.conflicts[0].header.reasonText.find("once you have answered") != std::string::npos;
    };
    const Lists renamed = with(Old, 12, 0, "New");
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, renamed, 10);
    Engine engine = engineOf(renamed);
    sync(record, renamed, engine, 15);
    expect(!says(planOf(Old, engine, record, 20)), "nothing waits: not said");
    Lists changed = Old;
    changed[0].members = {"a.mp3", "d.mp3"};
    const auto open = sync(record, changed, engine, 20);
    expectNameAsked(open, 12, "New", "Old", "with other tracks");
    expect(says(open) && engine == engineOf(renamed), "the question says that they wait");
    for (const bool given : {false, true}) {
        const std::string what = given ? "given: " : "kept: ";
        RekordboxBaseline one = record;
        Engine its = engine;
        const std::set<std::string> answer{key};
        const std::set<std::string> none;
        sync(one, changed, its, 21, given ? none : answer, given ? answer : none);
        const std::string name = given ? "Old" : "New";
        expect(its.contains(name) && its[name].members == Old[0].members, what + "the name first");
        const auto rest = sync(one, changed, its, 22);
        expect(rest.conflicts.empty() && rest.membership.size() == 2 && its[name].members == changed[0].members,
               what + "then what rekordbox changed in it");
        expect(planOf(changed, its, one, 23).empty(), what + "and nothing is left");
    }

    // In a folder that is asked about, the same.
    record = read(Old, 10);
    save(record, Old, with(Old, 20, 0, "Crate"), 10);
    engine = engineOf(with(Old, 20, 0, "Crate"));
    sync(record, with(Old, 20, 0, "Crate"), engine, 15);
    expect(!says(planOf(Old, engine, record, 20)), "a folder: nothing waits");
    Lists inside = Old;
    inside[2].members = {"c.mp3", "d.mp3"};
    expect(says(planOf(inside, engine, record, 20)), "a folder: a playlist in it waits");
}

// rekordbox gave the id to another playlist, with a track of the renamed one:
// whether it is the same comes before its name, as an answer about the name
// alone would have the other's tracks put into the one kept.
void testReusedIdAfterAPlayersVisit()
{
    Lists was = Old;
    was[0].members = {"a.mp3", "b.mp3", "c.mp3"};
    const Lists renamed = with(was, 12, 0, "New");
    RekordboxBaseline record = read(was, 10);
    save(record, was, renamed, 10);
    Engine engine = engineOf(renamed);
    sync(record, renamed, engine, 15);
    Lists another = with(was, 12, 0, "Third");
    another[0].members = {"a.mp3", "e.mp3", "f.mp3"};
    for (const std::uint64_t sequence : {20, 21}) {
        const auto p = sync(record, another, engine, sequence);
        expect(p.playlistsToRename.empty() && p.membership.empty() && p.playlistsToDelete.empty(), "another's: nothing ticked");
        expect(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:12" && !p.conflicts[0].keepDeclines
                   && !p.conflicts[0].rekordboxChoice.empty() && !p.conflicts[0].engineChoice.empty(),
               "another's: asked whether it is the same");
        expect(engine == engineOf(renamed) && pathIn(record, 12) == "New"
                   && record.findPlaylist(12)->members == was[0].members,
               "another's: Engine and the record keep theirs");
    }
    // The noted name says which one it is.
    another[0].title = "Old";
    expectNameAsked(planOf(another, engine, record, 22), 12, "New", "Old", "the noted name with other tracks");
}

void testFolderAfterAPlayersVisit()
{
    const Lists renamed = with(Old, 20, 0, "Crate");
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, renamed, 10);
    Engine engine = engineOf(renamed);
    sync(record, renamed, engine, 15);
    expectNameAsked(sync(record, Old, engine, 20), 20, "Crate", "Folder", "a folder");
    expect(pathIn(record, 20) == "Crate" && pathIn(record, 21) == "Crate/Inside", "a folder: recorded with what is in it");
    RekordboxBaseline given = record;
    Engine its = engine;
    sync(given, Old, its, 21, {}, {"playlist:20"});
    expect(its == engineOf(Old) && pathIn(given, 21) == "Folder/Inside" && planOf(Old, its, given, 22).empty(),
           "a folder: rekordbox's name taken");
    sync(record, Old, engine, 21, {"playlist:20"});
    expect(engine == engineOf(renamed) && planOf(Old, engine, record, 22).empty(), "a folder: kept");
}

// Renamed once more in Seabass, after rekordbox may have had the new name.
void testRenamedAgainAfterAPlayersVisit()
{
    const Lists renamed = with(Old, 12, 0, "New");
    const Lists newer = with(Old, 12, 0, "Newer");
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, renamed, 10);
    Engine engine = engineOf(renamed);
    sync(record, renamed, engine, 20);
    RekordboxBaseline back = record;
    save(record, renamed, newer, 20);
    for (const Lists *exported : {&Old, &renamed}) {
        expectNameAsked(planOf(*exported, engineOf(newer), record, 30), 12, "Newer", (*exported)[0].title, "renamed again");
    }
    save(back, renamed, Old, 20);
    expect(planOf(renamed, engineOf(Old), back, 30).empty() && planOf(Old, engineOf(Old), back, 30).empty(),
           "renamed back: rekordbox's later name is not ticked");

    // Over an export with the old name nothing is unsure.
    record = read(Old, 10);
    save(record, Old, renamed, 10);
    sync(record, Old, engine, 20);
    save(record, Old, newer, 20);
    expect(noted(record, 12) == "0 Old" && !renamedHere(record, 12)->unsure
               && planOf(Old, engineOf(newer), record, 30).empty(),
           "renamed again over the old name: kept without a question");
}

// The answer to rename it back is in the record, and the save stopped before
// Engine's was renamed: the new name and the note are back together.
void testStoppedSave()
{
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, with(Old, 12, 0, "New"), 10);
    const Export from = exportOf(Old);
    const std::set<std::string> key{"playlist:12"};
    RekordboxBaseline next =
        nextBaseline(&record, from.tracks, from.playlists, 20, key, key, {}, relativeOf, keyOf);
    expect(pathIn(next, 12) == "Old" && noted(next, 12) == "(none)", "renamed back: " + pathIn(next, 12));
    keepPreviousItems(next, &record, key);
    expect(pathIn(next, 12) == "New" && noted(next, 12) == "0 Old",
           "not landed: " + pathIn(next, 12) + ", " + noted(next, 12));
}

std::size_t rowsOf(const EngineUpdateProposal &p)
{
    return p.playlistsToCreate.size() + p.playlistsToRename.size() + p.playlistsToDelete.size() + p.membership.size()
        + p.conflicts.size() + p.engineOwnKept.size();
}

// `renamed` made of `was` in Seabass, then `exported` by rekordbox and synced
// twice: Engine has `want` after the first Sync, and the second has nothing
// left to do. `questions`: how many each Sync asks.
void check(const std::string &what, const Lists &was, const Lists &renamed, const Lists &exported, const Engine &want,
           std::size_t questions = 0)
{
    RekordboxBaseline record = read(was, 10);
    save(record, was, renamed, 10);
    Engine engine = engineOf(renamed);
    const auto first = sync(record, exported, engine, 20);
    expect(first.playlistsToRename.empty() && first.playlistsToDelete.empty(), what + ": no rename and no delete");
    expect(first.conflicts.size() == questions, what + ": " + std::to_string(first.conflicts.size()) + " questions");
    if (engine != want) {
        for (const auto &[path, node] : engine) {
            std::cerr << "  " << path << (node.folder ? "/" : "") << ":";
            for (const auto &member : node.members) {
                std::cerr << " " << member;
            }
            std::cerr << "\n";
        }
    }
    expect(engine == want, what + ": Engine as wanted");
    const auto second = sync(record, exported, engine, 21);
    expect(rowsOf(second) == questions && second.conflicts.size() == questions,
           what + ": the second Sync has " + std::to_string(rowsOf(second)) + " rows");
    expect(engine == want, what + ": the second Sync changes nothing");
    for (const List &list : renamed) {
        expect(pathIn(record, list.id) == joined(titlesOf(renamed, list)),
               what + ": recorded as " + pathIn(record, list.id));
    }
}

void testWhatRekordboxAdds()
{
    const Lists renamed = with(Old, 12, 0, "New");
    check("nothing else", Old, renamed, Old, engineOf(renamed));

    Lists exported = Old;
    exported[0].members = {"a.mp3", "d.mp3", "b.mp3"};
    Engine want = engineOf(renamed);
    want["New"].members = exported[0].members;
    check("a track put in", Old, renamed, exported, want);
    exported[0].members = {"b.mp3"};
    want["New"].members = exported[0].members;
    check("a track taken out", Old, renamed, exported, want);
    exported[0].members = {"b.mp3", "a.mp3"};
    want["New"].members = exported[0].members;
    check("another order", Old, renamed, exported, want);
    exported[0].members = {"d.mp3", "e.mp3", "f.mp3"};
    want["New"].members = exported[0].members;
    check("every track replaced", Old, renamed, exported, want);
}

// The hardest one: rekordbox adds a track to the playlist Seabass renamed,
// and makes a new one that has the new name. Engine's playlist of that name
// is the renamed one, whichever of the two has the lower id.
void testNewOneAtTheNewName()
{
    const Lists renamed = with(Old, 12, 0, "New");
    for (const std::uint32_t id : {40u, 3u}) {
        Lists exported = Old;
        exported[0].members = {"a.mp3", "b.mp3", "d.mp3"};
        exported.push_back({id, 0, "New", {"e.mp3", "f.mp3"}});
        Engine want = engineOf(renamed);
        want["New"].members = exported[0].members;
        const std::string what = "a new playlist at the new name, id " + std::to_string(id);
        check(what, Old, renamed, exported, want, 1);

        RekordboxBaseline record = read(Old, 10);
        save(record, Old, renamed, 10);
        const auto p = planOf(exported, engineOf(renamed), record, 20);
        expect(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:" + std::to_string(id)
                   && p.conflicts[0].header.reasonText.find("\"Old\"") != std::string::npos,
               what + ": the question is about the new one, and names both");
        for (const auto &edit : p.membership) {
            expect(edit.pdbId == 12 && edit.playlistPath == "New" && edit.header.checkedByDefault,
                   what + ": the added track goes into the renamed one");
        }
    }

    // A new one at the old name is just a new one.
    Lists exported = Old;
    exported.push_back({41, 0, "Old", {"e.mp3"}});
    Engine want = engineOf(renamed);
    want["Old"] = {false, {"e.mp3"}};
    check("a new playlist at the old name", Old, renamed, exported, want);
}

void testFoldersAndMoves()
{
    const Lists crate = with(Old, 20, 0, "Crate");
    Lists exported = Old;
    exported[2].members = {"c.mp3", "d.mp3"};
    exported.push_back({42, 20, "Third", {"e.mp3"}});
    Engine want = engineOf(crate);
    want["Crate/Inside"].members = exported[2].members;
    want["Crate/Third"] = {false, {"e.mp3"}};
    check("what rekordbox puts into a renamed folder", Old, crate, exported, want);

    const Lists moved = with(Old, 12, 20, "Old");
    exported = Old;
    exported[0].members = {"a.mp3", "b.mp3", "d.mp3"};
    want = engineOf(moved);
    want["Folder/Old"].members = exported[0].members;
    check("a moved playlist", Old, moved, exported, want);

    // Into a folder made in Seabass, which the export does not have.
    Lists made = with(Old, 12, 50, "Old");
    made.push_back({50, 0, "Made", {}, true});
    want = engineOf(made);
    want["Made/Old"].members = exported[0].members;
    check("moved into a new folder", Old, made, exported, want);

    // The folder it is in renamed as well, and two that swapped their names.
    const Lists both = with(with(Old, 20, 0, "Crate"), 21, 20, "Within");
    check("a playlist and its folder", Old, both, Old, engineOf(both));
    Lists two = Old;
    two.push_back({13, 0, "Other", {"e.mp3"}});
    const Lists swapped = with(with(two, 12, 0, "Other"), 13, 0, "Old");
    check("two names swapped", two, swapped, two, engineOf(swapped));
}

// Engine's renamed back on the player, or in Browse: one name in both.
void testRenamedBackInEngine()
{
    RekordboxBaseline record = read(Old, 10);
    save(record, Old, with(Old, 12, 0, "New"), 10);
    Lists exported = Old;
    exported[0].members = {"a.mp3", "b.mp3", "d.mp3"};
    Engine engine = engineOf(Old);
    const auto p = sync(record, exported, engine, 20);
    expect(p.playlistsToCreate.empty() && p.conflicts.empty() && engine == engineOf(exported),
           "Engine has the old name again: paired there");
    // One name in all: what rekordbox does next is rekordbox's.
    expect(pathIn(record, 12) == "Old" && noted(record, 12) == "(none)", "recorded as " + pathIn(record, 12));
    const auto gone = planOf({Old[1], Old[2]}, engine, record, 21);
    expect(gone.playlistsToDelete.size() == 1 && gone.playlistsToDelete[0].path == "Old", "deleted in rekordbox: offered");
    const auto renamed = planOf(with(exported, 12, 0, "New"), engine, record, 21);
    expect(renamed.playlistsToRename.size() == 1 && renamed.playlistsToRename[0].toPath == "New"
               && renamed.playlistsToCreate.empty(),
           "renamed in rekordbox: offered");
}

// #571. A playlist of three, turned round in Seabass.
const std::string OrderKey = "order:12";
using Keys = std::vector<std::string>;

Lists ordered(const Keys &members)
{
    return {{12, 0, "Set", members}};
}

const Keys Earlier = {"a.mp3", "b.mp3", "c.mp3"};
const Keys Turned = {"c.mp3", "b.mp3", "a.mp3"};

RekordboxBaseline turned()
{
    RekordboxBaseline record = read(ordered(Earlier), 10);
    save(record, ordered(Earlier), ordered(Turned), 10);
    return record;
}

Keys keepOnly(Keys keys, const Keys &these)
{
    std::erase_if(keys, [&](const std::string &key) { return std::find(these.begin(), these.end(), key) == these.end(); });
    return keys;
}

Keys notedOrder(const RekordboxBaseline &record)
{
    const auto note = reorderedHere(record, 12);
    return note ? note->was : Keys();
}

// The one question, and nothing ticked beside it but `added`.
void expectAsked(const EngineUpdateProposal &p, const std::string &what, std::size_t added = 0)
{
    expect(p.conflicts.size() == 1 && p.conflicts[0].header.key == OrderKey && !p.conflicts[0].header.checkedByDefault
               && !p.conflicts[0].rekordboxChoice.empty() && !p.conflicts[0].engineSide.empty(),
           what + ": one question about the order");
    expect(p.membership.size() == added, what + ": " + std::to_string(p.membership.size()) + " rows beside it");
}

void testTheOrderNote()
{
    RekordboxBaseline record = turned();
    expect(notedOrder(record) == Earlier && record.findPlaylist(12)->members == Turned, "an order changed is noted");
    for (const auto &[key, text] : record.declined) {
        expect(!text.empty() && !parseItemKey(key) && isItemOriginKey(key), "an older Seabass finds no answer in " + key);
    }
    // Again, and then a save that leaves it: still what rekordbox has.
    const Keys again = {"b.mp3", "c.mp3", "a.mp3"};
    save(record, ordered(Turned), ordered(again), 11);
    save(record, ordered(again), ordered(again), 12);
    expect(notedOrder(record) == Earlier, "changed twice, the first order");
    save(record, ordered(again), ordered(Earlier), 13);
    expect(record.declined.empty(), "put back as it was: nothing to note");

    // Tracks put in or taken out are no other order.
    record = read(ordered(Earlier), 10);
    save(record, ordered(Earlier), ordered({"a.mp3", "d.mp3", "c.mp3"}), 10);
    expect(notedOrder(record).empty(), "a track put in is no other order");

    // Over the earlier order an export brought back.
    record = turned();
    const Engine engine = engineOf(ordered(Turned));
    save(record, ordered(Earlier), ordered(Earlier), 20, true, &engine);
    expect(notedOrder(record) == Earlier && record.findPlaylist(12)->members == Turned, "a save over the export leaves it");
    // An order the save did not make, in both by now, is rekordbox's.
    const Keys third = {"b.mp3", "a.mp3", "c.mp3"};
    save(record, ordered(third), ordered(third), 30);
    expect(notedOrder(record).empty() && record.findPlaylist(12)->members == third, "an order rekordbox made ends it");

    // Over a third order that no Sync has seen, that one is rekordbox's.
    record = turned();
    save(record, ordered(third), ordered({"a.mp3", "c.mp3", "b.mp3"}), 20);
    expect(notedOrder(record) == third, "noted is the order rekordbox had last");

    // The playlist gone, the note is.
    record = turned();
    save(record, ordered(Turned), {}, 11);
    expect(record.declined.empty(), "gone with its playlist");
}

void testTheOrderQuestion()
{
    // Left open: asked at every Sync, and nothing written.
    RekordboxBaseline record = turned();
    Engine engine = engineOf(ordered(Turned));
    sync(record, ordered(Turned), engine, 11);
    expect(notedOrder(record) == Earlier, "what Seabass wrote is no word from rekordbox");
    for (const std::uint64_t sequence : {20, 21}) {
        expectAsked(sync(record, ordered(Earlier), engine, sequence), "left open");
        expect(engine["Set"].members == Turned && record.findPlaylist(12)->members == Turned
                   && notedOrder(record) == Earlier,
               "left open: Engine and the record keep theirs");
    }

    // Engine's: not asked again, also after a track added in rekordbox or
    // another change in Seabass.
    sync(record, ordered(Earlier), engine, 22, {OrderKey});
    expect(rowsOf(planOf(ordered(Earlier), engine, record, 23)) == 0, "Engine's order kept: not asked again");
    const Keys more = {"a.mp3", "d.mp3", "b.mp3", "c.mp3"};
    const auto added = sync(record, ordered(more), engine, 24);
    expect(added.conflicts.empty() && added.membership.size() == 1, "kept, and a track added: only that one");
    expect(engine["Set"].members == Keys({"c.mp3", "b.mp3", "a.mp3", "d.mp3"}), "it goes after the one before it");
    expect(rowsOf(planOf(ordered(more), engine, record, 25)) == 0, "and then nothing is left");
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(Earlier), engine, 20, {OrderKey});
    const Keys again = {"b.mp3", "c.mp3", "a.mp3"};
    save(record, ordered(Earlier), ordered(again), 20);
    expect(rowsOf(planOf(ordered(Earlier), engineOf(ordered(again)), record, 30)) == 0,
           "kept, and changed again in Seabass: not asked again");

    // rekordbox's: Engine has it, and the note has done its work.
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(Earlier), engine, 20, {}, {OrderKey});
    expect(engine["Set"].members == Earlier && record.findPlaylist(12)->members == Earlier && notedOrder(record).empty(),
           "rekordbox's order taken");
    expect(rowsOf(planOf(ordered(Earlier), engine, record, 21)) == 0, "and nothing is left");

    // Its answer in the record, and the save stopped before Engine had it.
    record = turned();
    const Export from = exportOf(ordered(Earlier));
    const std::set<std::string> key{OrderKey};
    RekordboxBaseline next =
        nextBaseline(&record, from.tracks, from.playlists, 20, key, key, {}, relativeOf, keyOf);
    expect(next.findPlaylist(12)->members == Earlier && notedOrder(next).empty(), "taken, in the record");
    keepPreviousItems(next, &record, key);
    expect(next.findPlaylist(12)->members == Turned && notedOrder(next) == Earlier, "not landed: as it was, with the note");

    // Exported, turned round here and saved again before any Sync.
    record = read(ordered(Earlier), 10);
    save(record, ordered(Earlier), ordered(Turned), 20, false);
    save(record, ordered(Turned), ordered(Turned), 21, false);
    engine = engineOf(ordered(Turned));
    sync(record, ordered(Turned), engine, 22);
    expect(notedOrder(record) == Earlier, "changed between an export and its Sync");

    // The player has yet another: rekordbox's is still the earlier one.
    record = turned();
    expectAsked(planOf(ordered(Earlier), engineOf(ordered(again)), record, 20), "changed on the player too");
}

void testTheOrderAndRekordboxsChanges()
{
    // A track added in rekordbox goes in, and does not answer the question.
    const Keys more = {"a.mp3", "d.mp3", "b.mp3", "c.mp3"};
    RekordboxBaseline record = turned();
    Engine engine = engineOf(ordered(Turned));
    expectAsked(sync(record, ordered(more), engine, 20), "a track added", 1);
    expect(engine["Set"].members == Keys({"c.mp3", "b.mp3", "a.mp3", "d.mp3"}), "the added track is in, the order stays");
    expectAsked(planOf(ordered(more), engine, record, 21), "the added track in");
    // Both at once: just as rekordbox has it.
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(more), engine, 20, {}, {OrderKey});
    expect(engine["Set"].members == more && notedOrder(record).empty(), "added, with rekordbox's order");

    // One taken out in rekordbox, the others as before.
    record = turned();
    engine = engineOf(ordered(Turned));
    expectAsked(sync(record, ordered({"a.mp3", "c.mp3"}), engine, 20), "a track taken out", 1);
    expect(engine["Set"].members == Keys({"c.mp3", "a.mp3"}), "the track is out, the order stays");

    // A third order is asked about too, also after the answer to keep
    // Engine's over the earlier one.
    const Keys third = {"b.mp3", "a.mp3", "c.mp3"};
    record = turned();
    engine = engineOf(ordered(Turned));
    for (const std::uint64_t sequence : {20, 21}) {
        expectAsked(sync(record, ordered(third), engine, sequence), "a third order");
        expect(engine["Set"].members == Turned && notedOrder(record) == third, "a third order: Engine's stays");
    }
    sync(record, ordered(third), engine, 22, {}, {OrderKey});
    expect(engine["Set"].members == third && notedOrder(record).empty(), "a third order taken");
    const auto next = sync(record, ordered(Earlier), engine, 23);
    expect(next.conflicts.empty() && engine["Set"].members == Earlier, "and one after that is a change as ever");
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(Earlier), engine, 20, {OrderKey});
    // Kept again, with a track put in by the same Sync.
    const Keys thirdAndMore = {"b.mp3", "d.mp3", "a.mp3", "c.mp3"};
    expectAsked(planOf(ordered(third), engine, record, 30), "kept, and then a third order");
    expectAsked(sync(record, ordered(thirdAndMore), engine, 30, {OrderKey}), "a third order and a track", 1);
    expect(keepOnly(engine["Set"].members, Turned) == Turned && engine["Set"].members.size() == 4
               && notedOrder(record) == thirdAndMore,
           "the track is in, Engine's order stays");
    expect(rowsOf(planOf(ordered(thirdAndMore), engine, record, 31)) == 0, "kept over it: not asked again");

    // Given at once, its note goes.
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(third), engine, 20, {}, {OrderKey});
    expect(engine["Set"].members == third && notedOrder(record).empty(), "a third order taken at once");

    // Seabass's order under a higher number: a player raises it too, so it is
    // no word that rekordbox has that order.
    record = turned();
    engine = engineOf(ordered(Turned));
    expect(rowsOf(sync(record, ordered(Turned), engine, 15)) == 0 && notedOrder(record) == Earlier, "one order in both");
    expectAsked(sync(record, ordered(Earlier), engine, 20), "the earlier order after a player's visit");

    // Renamed as well: asked about the order alone.
    record = turned();
    Lists renamed = ordered(Turned);
    renamed[0].title = "Night";
    save(record, ordered(Turned), renamed, 11);
    expectAsked(planOf(ordered(Earlier), engineOf(renamed), record, 20), "renamed too");
}

// Tracks put in after the answer to keep Engine's order: they ask nothing. A
// move of one in rekordbox asks about its order again, and ticks nothing.
void testTheOrderAndLaterTracks()
{
    const Keys more = {"a.mp3", "b.mp3", "c.mp3", "d.mp3", "e.mp3"};
    const Keys swapped = {"a.mp3", "b.mp3", "c.mp3", "e.mp3", "d.mp3"};
    for (const bool kept : {true, false}) {
        const std::string what = kept ? "kept: " : "left open: ";
        RekordboxBaseline record = turned();
        Engine engine = engineOf(ordered(Turned));
        sync(record, ordered(Earlier), engine, 20, kept ? std::set<std::string>{OrderKey} : std::set<std::string>());
        const auto added = sync(record, ordered(more), engine, 21);
        expect(added.membership.size() == 2 && added.conflicts.empty() == kept, what + "two tracks put in");
        expect(notedOrder(record) == more, what + "they are noted where rekordbox has them");
        const auto quiet = sync(record, ordered(more), engine, 22);
        expect(quiet.membership.empty() && quiet.conflicts.empty() == kept, what + "nothing new after that");
        const Keys has = engine["Set"].members;
        for (const std::uint64_t sequence : {23, 24}) {
            expectAsked(sync(record, ordered(swapped), engine, sequence), what + "the two swapped in rekordbox");
            expect(engine["Set"].members == has && notedOrder(record) == swapped, what + "Engine's stays, theirs is noted");
        }
        RekordboxBaseline theirs = record;
        Engine its = engine;
        sync(theirs, ordered(swapped), its, 25, {}, {OrderKey});
        expect(its["Set"].members == swapped && notedOrder(theirs).empty(), what + "rekordbox's taken");
        sync(record, ordered(swapped), engine, 25, {OrderKey});
        expect(engine["Set"].members == has && rowsOf(planOf(ordered(swapped), engine, record, 26)) == 0,
               what + "Engine's kept over it: not asked again");
    }

    // One taken out in rekordbox, and put back in another place: only that.
    RekordboxBaseline record = turned();
    Engine engine = engineOf(ordered(Turned));
    sync(record, ordered(Earlier), engine, 20, {OrderKey});
    sync(record, ordered({"a.mp3", "c.mp3"}), engine, 21);
    const auto back = sync(record, ordered({"b.mp3", "a.mp3", "c.mp3"}), engine, 22);
    expect(back.conflicts.empty() && back.membership.size() == 1, "taken out and put back: one track put in");

    // Kept, changed again here, and a Sync before the next export.
    record = turned();
    engine = engineOf(ordered(Turned));
    sync(record, ordered(Earlier), engine, 20, {OrderKey});
    const Keys again = {"b.mp3", "c.mp3", "a.mp3"};
    save(record, ordered(Earlier), ordered(again), 20);
    engine = engineOf(ordered(again));
    sync(record, ordered(again), engine, 21);
    expect(rowsOf(planOf(ordered(Earlier), engine, record, 30)) == 0, "kept, also after a Sync of Seabass's own order");
}

// A track rekordbox has twice in the list and Engine once: the record does not
// take the new order at the save, only at the next Sync.
void testTheOrderWithATrackTwice()
{
    const Keys earlier = {"a.mp3", "b.mp3", "a.mp3", "c.mp3"};
    const Keys now = {"c.mp3", "b.mp3", "a.mp3", "a.mp3"};
    for (const bool twice : {false, true}) {
        const std::string what = twice ? "changed twice: " : "a track twice: ";
        RekordboxBaseline record = read(ordered(earlier), 10);
        Engine engine = engineOf(ordered(Turned));
        std::uint64_t sequence = 10;
        if (twice) {
            const Keys first = {"b.mp3", "a.mp3", "a.mp3", "c.mp3"};
            const Engine has = engineOf(ordered({"b.mp3", "a.mp3", "c.mp3"}));
            save(record, ordered(earlier), ordered(first), sequence++, true, &has);
            save(record, ordered(first), ordered(now), sequence++, true, &engine);
        } else {
            save(record, ordered(earlier), ordered(now), sequence++, true, &engine);
        }
        expect(record.findPlaylist(12)->members == earlier && notedOrder(record) == earlier,
               what + "noted, though the record has the earlier order");
        expect(rowsOf(sync(record, ordered(now), engine, sequence)) == 0, what + "both alike: nothing to do");
        expect(record.findPlaylist(12)->members == now && notedOrder(record) == earlier, what + "the Sync takes the order");

        // By a number a player raised, the same.
        RekordboxBaseline raised = read(ordered(earlier), 10);
        save(raised, ordered(earlier), ordered(now), 10, true, &engine);
        sync(raised, ordered(now), engine, 15);
        expect(notedOrder(raised) == earlier, what + "still noted after a player's visit");

        // Engine did not get it: asked, as any other order.
        if (!twice) {
            RekordboxBaseline halfway = read(ordered(earlier), 10);
            Engine old = engineOf(ordered(Earlier));
            save(halfway, ordered(earlier), ordered(now), 10, true, &old);
            const auto rest = sync(halfway, ordered(now), old, 11);
            expectAsked(rest, what + "the rest of a stopped save");
            expect(old["Set"].members == Earlier && notedOrder(halfway) == earlier, what + "Engine as it was");
            sync(halfway, ordered(now), old, 11, {}, {OrderKey});
            expect(old["Set"].members == Turned && notedOrder(halfway) == earlier, what + "given, and still noted");
        }

        // rekordbox's own again.
        RekordboxBaseline theirs = record;
        Engine its = engine;
        expectAsked(sync(record, ordered(earlier), engine, 20), what + "the export");
        expect(engine["Set"].members == Turned, what + "Engine keeps Seabass's order");
        sync(record, ordered(earlier), engine, 21, {OrderKey});
        expect(rowsOf(planOf(ordered(earlier), engine, record, 22)) == 0, what + "Engine's kept: not asked again");
        sync(theirs, ordered(earlier), its, 20, {}, {OrderKey});
        expect(its["Set"].members == Earlier && notedOrder(theirs).empty(), what + "rekordbox's taken");
        expect(rowsOf(planOf(ordered(earlier), its, theirs, 21)) == 0, what + "and nothing is left");
    }
}

// Sorted in Seabass and in rekordbox alike, and then back in Seabass: what
// rekordbox has is the order it was given there.
void testSortedBackHere()
{
    RekordboxBaseline record = turned();
    Engine engine = engineOf(ordered(Turned));
    sync(record, ordered(Turned), engine, 20);
    save(record, ordered(Turned), ordered(Earlier), 20);
    engine = engineOf(ordered(Earlier));
    expect(notedOrder(record) == Turned, "sorted back: rekordbox's order is noted");
    expect(rowsOf(planOf(ordered(Earlier), engine, record, 30)) == 0, "sorted back: nothing where rekordbox never had it");
    expectAsked(sync(record, ordered(Turned), engine, 30), "sorted back, and the next export");
    expect(engine["Set"].members == Earlier, "sorted back: Engine's stays");
}

// Seabass moves a track in each library's own list. Where the two are in
// different orders, export.pdb then has rekordbox's with that move, and Seabass's
// number: still not the order the DJ kept.
void testAMoveOverTwoOrders()
{
    const Keys theirs = {"a.mp3", "b.mp3", "c.mp3", "d.mp3"};
    const Keys ours = {"d.mp3", "c.mp3", "b.mp3", "a.mp3"};
    const Keys theirsMoved = {"c.mp3", "a.mp3", "b.mp3", "d.mp3"};
    const Keys oursMoved = {"c.mp3", "d.mp3", "b.mp3", "a.mp3"};
    for (const bool kept : {true, false}) {
        const std::string what = kept ? "kept, and a move here: " : "left open, and a move here: ";
        RekordboxBaseline record = read(ordered(theirs), 10);
        save(record, ordered(theirs), ordered(ours), 10);
        Engine engine = engineOf(ordered(ours));
        sync(record, ordered(theirs), engine, 20, kept ? std::set<std::string>{OrderKey} : std::set<std::string>());
        engine = engineOf(ordered(oursMoved));
        save(record, ordered(theirs), ordered(theirsMoved), 20, true, &engine);
        expectAsked(sync(record, ordered(theirsMoved), engine, 21), what + "the next Sync");
        expect(engine["Set"].members == oursMoved && notedOrder(record) == theirs, what + "Engine's order stands");

        RekordboxBaseline given = record;
        Engine its = engine;
        sync(given, ordered(theirsMoved), its, 21, {}, {OrderKey});
        expect(its["Set"].members == theirsMoved, what + "rekordbox's given");
        expectAsked(planOf(ordered(theirs), its, given, 30), what + "its own order again");

        sync(record, ordered(theirsMoved), engine, 21, {OrderKey});
        expect(rowsOf(planOf(ordered(theirsMoved), engine, record, 21)) == 0, what + "kept: not asked again");
        // A player's visit, and a Sync of it.
        expect(rowsOf(sync(record, ordered(theirsMoved), engine, 25)) == 0
                   && rowsOf(planOf(ordered(theirsMoved), engine, record, 26)) == 0,
               what + "nor by a higher number");
        expectAsked(sync(record, ordered(theirs), engine, 30), what + "the next export");
        expect(engine["Set"].members == oursMoved, what + "Engine's order still stands");
    }
}

void testPlaces()
{
    using Places = std::vector<std::pair<std::string, std::string>>;
    expect(inOrderOfPlaces(Places{{"d", "a"}, {"a", ""}, {"b", "d"}, {"c", "b"}}) == std::vector<std::size_t>({1, 0, 2, 3}),
           "each after the one it goes behind");
    expect(inOrderOfPlaces(Places{{"a", "b"}, {"b", "a"}}).size() == 2, "two that name each other end too");
}

}  // namespace

int main()
{
    testTheNote();
    testOlderSeabassSkipsTheNote();
    testNothingTicked();
    testFolder();
    testNoPlaceForIt();
    testWhatRekordboxAdds();
    testNewOneAtTheNewName();
    testFoldersAndMoves();
    testRenamedBackInEngine();
    testRenamedBeforeTheSync();
    testNameAfterAPlayersVisit();
    testTracksWaitForTheName();
    testReusedIdAfterAPlayersVisit();
    testFolderAfterAPlayersVisit();
    testRenamedAgainAfterAPlayersVisit();
    testStoppedSave();
    testTheOrderNote();
    testTheOrderQuestion();
    testTheOrderAndRekordboxsChanges();
    testTheOrderAndLaterTracks();
    testTheOrderWithATrackTwice();
    testAMoveOverTwoOrders();
    testSortedBackHere();
    testPlaces();
    assert(failed == 0);
    std::cout << "playlists_renamed_here OK\n";
    return 0;
}
