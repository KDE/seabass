// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #571: a playlist whose tracks Seabass put in another order, and then an
// export from rekordbox, whose own collection still has the earlier one. The
// record notes that order, so a Sync does not take it for a change made in
// rekordbox. Through a Seabass save, exports and Syncs, each planned and
// recorded as the page does it, over a small model of Engine.

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/playlists_reordered_here.hpp"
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

// The cues each side has now, by a track's key: none but in the test of both
// notes.
using Cues = std::map<std::string, std::vector<CuePoint>>;
Cues rekordboxCues;
Cues engineCues;

void giveCues(std::vector<Track> &tracks, const Cues &cues)
{
    for (Track &track : tracks) {
        if (const auto has = cues.find(track.filename); has != cues.end()) {
            track.cues = has->second;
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
    giveCues(out.tracks, rekordboxCues);
    for (const List &list : lists) {
        PlaylistInfo info;
        info.titles = titlesOf(lists, list);
        info.path = joined(info.titles);
        info.folder = list.folder;
        info.id = list.id;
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
    giveCues(in.engine, engineCues);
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
            for (const auto &item : row.header.cueItems) {
                out.offered.insert(item.key);
            }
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
    std::vector<MembershipEdit> edits;
    each(p.membership, [&](const MembershipEdit &edit) { edits.push_back(edit); });
    for (const auto &conflict : p.conflicts) {
        if (answered.contains(conflict.header.key)) {
            for (const auto &edit : conflict.rekordboxChoice) {
                edits.push_back(std::get<MembershipEdit>(edit));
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
    std::map<std::string, std::string> declined;
    for (const auto &conflict : p.conflicts) {
        if (kept.contains(conflict.header.key)) {
            if (conflict.keepDeclines) {
                declined[conflict.header.key] = conflict.header.rekordboxState;
            } else {
                written.applied.insert(conflict.header.key);
                for (const auto &item : conflict.header.cueItems) {
                    written.applied.insert(item.key);
                }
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

std::size_t rowsOf(const EngineUpdateProposal &p)
{
    return p.playlistsToCreate.size() + p.playlistsToRename.size() + p.playlistsToDelete.size() + p.membership.size()
        + p.conflicts.size() + p.engineOwnKept.size();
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

// #560 and #571 on one playlist: Seabass wrote a hot cue on a track of it and
// turned it round, and the export brings both back as they were. Two questions
// that do not answer each other, and neither's mark is lost to the other's.
void testACueOfSeabassToo()
{
    const auto pad = [](double ms) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = 2;
        cue.positionMs = ms;
        return std::vector<CuePoint>{cue};
    };
    const std::string track = "b.mp3";
    const std::string cueKey = cueItemKey(track, pad(0.0).front());
    const auto cueQuestion = [&](const EngineUpdateProposal &p) {
        for (const auto &conflict : p.conflicts) {
            const auto &items = conflict.header.cueItems;
            if (conflict.header.key == cueKey
                || std::any_of(items.begin(), items.end(), [&](const auto &item) { return item.key == cueKey; })) {
                return conflict.header.key;
            }
        }
        return std::string();
    };
    const auto asksOrder = [](const EngineUpdateProposal &p) {
        return std::any_of(p.conflicts.begin(), p.conflicts.end(),
                           [](const EngineUpdateConflict &conflict) { return conflict.header.key == OrderKey; });
    };
    const auto seabassHasTheCue = [&](const RekordboxBaseline &record) {
        const BaselineTrack *row = record.findTrack(track);
        return row && row->cues.size() == 1 && row->cues[0].origin == ValueOrigin::Seabass
            && row->cues[0].cue.positionMs == 20000.0;
    };
    for (const bool cueFirst : {true, false}) {
        const std::string what = cueFirst ? "cue, then order: " : "order, then cue: ";
        rekordboxCues = {{track, pad(10000.0)}};
        RekordboxBaseline before = read(ordered(Earlier), 10);
        const auto writeCue = [&] {
            rekordboxCues = engineCues = {{track, pad(20000.0)}};
            expect(recordSeabassWrites(before, {{track, pad(20000.0), std::nullopt}}).empty(), what + "the cue is recorded");
        };
        if (cueFirst) {
            writeCue();
        }
        save(before, ordered(Earlier), ordered(Turned), 10);
        if (!cueFirst) {
            writeCue();
        }
        expect(seabassHasTheCue(before) && notedOrder(before) == Earlier, what + "both are recorded");

        // The export. Left open, both are asked at every Sync.
        rekordboxCues = {{track, pad(10000.0)}};
        RekordboxBaseline record = before;
        Engine engine = engineOf(ordered(Turned));
        for (const std::uint64_t sequence : {20, 21}) {
            const auto p = sync(record, ordered(Earlier), engine, sequence);
            expect(p.conflicts.size() == 2 && asksOrder(p) && !cueQuestion(p).empty(), what + "both are asked");
            expect(p.membership.empty() && p.cuesToEngine.empty() && p.cuesToRekordbox.empty(), what + "nothing is ticked");
            expect(seabassHasTheCue(record) && notedOrder(record) == Earlier && record.findPlaylist(12)->members == Turned,
                   what + "left open, the record keeps both");
        }
        const std::string cueRow = cueQuestion(planOf(ordered(Earlier), engine, record, 22));

        // One answered, the other is still asked.
        RekordboxBaseline one = record;
        Engine its = engine;
        sync(one, ordered(Earlier), its, 22, {OrderKey});
        auto next = planOf(ordered(Earlier), its, one, 23);
        expect(!asksOrder(next) && !cueQuestion(next).empty() && seabassHasTheCue(one), what + "Engine's order kept");
        one = record;
        its = engine;
        sync(one, ordered(Earlier), its, 22, {}, {OrderKey});
        next = planOf(ordered(Earlier), its, one, 23);
        expect(its["Set"].members == Earlier && notedOrder(one).empty() && !asksOrder(next) && !cueQuestion(next).empty()
                   && seabassHasTheCue(one),
               what + "rekordbox's order taken");
        one = record;
        its = engine;
        sync(one, ordered(Earlier), its, 22, {cueRow});
        next = planOf(ordered(Earlier), its, one, 23);
        expect(asksOrder(next) && cueQuestion(next).empty() && notedOrder(one) == Earlier, what + "Engine's cue kept");

        // Both kept: nothing is left to ask.
        sync(record, ordered(Earlier), engine, 22, {OrderKey, cueRow});
        expect(planOf(ordered(Earlier), engine, record, 23).empty(), what + "both kept, asked once");
        expect(engine["Set"].members == Turned && notedOrder(record) == Earlier, what + "both kept, the order's note stays");
    }
    rekordboxCues.clear();
    engineCues.clear();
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
    testTheOrderNote();
    testTheOrderQuestion();
    testTheOrderAndRekordboxsChanges();
    testTheOrderAndLaterTracks();
    testTheOrderWithATrackTwice();
    testAMoveOverTwoOrders();
    testSortedBackHere();
    testACueOfSeabassToo();
    testPlaces();
    assert(failed == 0);
    std::cout << "playlists_reordered_here OK\n";
    return 0;
}
