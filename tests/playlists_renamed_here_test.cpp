// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #562: a playlist renamed or moved in Seabass, and then an export from
// rekordbox, whose own collection still has it as it was. The record notes
// where rekordbox had it, so a Sync does not take the old name for a rename
// made in rekordbox. Through a Seabass save, exports and Syncs, each planned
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
        std::cerr << "FAIL #562: " << what << "\n";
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
// export no Sync has seen leaves the record at its own number.
void save(RekordboxBaseline &record, const Lists &before, const Lists &after, std::uint64_t sequence,
          bool synced = true)
{
    const RekordboxBaseline was = read(before, sequence);
    const RekordboxBaseline now = read(after, sequence + 1);
    EngineAfterSave engine;
    for (const auto &track : now.tracks) {
        engine.tracks[track.pathKey] = {track.rating, track.comment, 1};
    }
    for (const auto &playlist : now.playlists) {
        const BaselinePlaylist *there = was.findPlaylistByPath(playlist.path);
        engine.playlists[playlist.path] = {playlist.folder, 1, playlist.members, {}, !there || there->id != playlist.id};
    }
    adoptAgreed(record, was, now, engine);
    record.pdbSequence = synced ? sequence + 1 : record.pdbSequence;
}

struct Written
{
    std::set<std::string> offered;
    std::set<std::string> applied;
};

// The rows ticked by default, on Engine: as the page saves them.
Written applyTicked(const EngineUpdateProposal &p, Engine &engine)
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
    each(p.playlistsToRename, [&](const PlaylistRename &rename) {
        assert(engine.contains(rename.fromPath) && !engine.contains(rename.toPath));
        Engine moved;
        for (const auto &[path, node] : engine) {
            const bool with = path == rename.fromPath || path.starts_with(rename.fromPath + "/");
            moved[with ? rename.toPath + path.substr(rename.fromPath.size()) : path] = node;
        }
        engine = moved;
    });
    each(p.playlistsToCreate, [&](const PlaylistCreate &create) {
        expect(!engine.contains(create.path), "created twice: " + create.path);
        engine[create.path] = {create.folder, {}};
    });
    each(p.membership, [&](const MembershipEdit &edit) {
        assert(engine.contains(edit.playlistPath));
        auto &members = engine[edit.playlistPath].members;
        if (edit.kind == MembershipEdit::Kind::Remove) {
            std::erase(members, edit.pathKey);
        }
    });
    each(p.membership, [&](const MembershipEdit &edit) {
        auto &members = engine[edit.playlistPath].members;
        if (edit.kind == MembershipEdit::Kind::Add) {
            const auto after = std::find(members.begin(), members.end(), edit.afterPathKey);
            members.insert(after == members.end() ? members.begin() : after + 1, edit.pathKey);
        }
    });
    each(p.playlistsToDelete, [&](const PlaylistDelete &del) {
        std::erase_if(engine, [&](const auto &entry) {
            return entry.first == del.path || entry.first.starts_with(del.path + "/");
        });
    });
    return out;
}

// One Sync, planned, saved, recorded: with nothing answered, or the questions
// in `kept` with Engine's side.
EngineUpdateProposal sync(RekordboxBaseline &record, const Lists &rekordbox, Engine &engine, std::uint64_t sequence,
                          const std::set<std::string> &kept = {})
{
    const EngineUpdateProposal p = planOf(rekordbox, engine, record, sequence);
    std::map<std::string, std::set<std::string>> had;
    for (const auto &[path, node] : engine) {
        had[path].insert(node.members.begin(), node.members.end());
    }
    Written written = applyTicked(p, engine);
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

    // Renamed in rekordbox too: both names agree, and the note is done with.
    sync(record, renamed, engine, 30);
    expect(noted(record, 12) == "(none)", "one name in both: " + noted(record, 12));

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
    testStoppedSave();
    assert(failed == 0);
    std::cout << "playlists_renamed_here OK\n";
    return 0;
}
