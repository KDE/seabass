// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::EngineUpdatePlanner for tracks, playlists, membership, metadata
// and cues: one case per row of the three-way table and per section of
// docs/sync-after-rekordbox-export-plan.md, the fallback without a
// baseline, and idempotence (plan, apply in memory, plan again is empty).
// Every expected value is pinned by hand from the input as written.

#include "application/genre_spelling.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/matching_policy.hpp"

#include "titled_playlists.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

using namespace seabass::domain;

namespace
{

const std::string StickRoot = "/stick/";
const std::string Since = ", and that is not synced yet";

std::string stickRelative(const std::string &filePath)
{
    return filePath.rfind(StickRoot, 0) == 0 ? filePath.substr(StickRoot.size()) : std::string();
}

// Lowercase, so a key visibly differs from the path it came from.
std::string lowerKey(const std::string &path)
{
    std::string key = path;
    for (char &c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return key;
}

std::string keyOf(const Track &t)
{
    return lowerKey(stickRelative(t.filePath));
}

Track track(const std::string &format, const std::string &id, const std::string &relative,
            std::vector<PlaylistMembership> playlists = {}, std::optional<int> rating = std::nullopt)
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = StickRoot + relative;
    t.filename = relative.substr(relative.rfind('/') + 1);
    t.title = relative;  // distinct per file, so no two are the same song by accident
    t.artist = "Artist";
    t.durationSeconds = 200.0;
    t.fileSizeBytes = 1000;  // present on the stick: no name fallback in matchTracks
    t.playlists = std::move(playlists);
    t.rating = rating;
    return t;
}

Track rb(const std::string &id, const std::string &relative, std::vector<PlaylistMembership> playlists = {},
         std::optional<int> rating = std::nullopt)
{
    return track("rekordbox", id, relative, std::move(playlists), rating);
}

Track en(const std::string &id, const std::string &relative, std::vector<PlaylistMembership> playlists = {},
         std::optional<int> rating = std::nullopt)
{
    return track("engine", id, relative, std::move(playlists), rating);
}

// One stick: both catalogs as the readers give them.
struct World
{
    bool readerGivesTitles = true;  // rekordbox's playlists, where the test names none
    std::vector<Track> rekordbox;
    std::vector<Track> engine;
    std::vector<PlaylistInfo> rekordboxPlaylists;
    std::vector<EnginePlaylistInfo> enginePlaylists;
    std::map<std::string, std::int64_t> importKey;
    std::set<std::string> missingFiles;  // stick-relative
};

// A record that marks Seabass's additions (#559), none of them here: every
// item in it is rekordbox's.
RekordboxBaseline baselineOf(const World &w)
{
    RekordboxBaseline b =
        baselineFrom(w.rekordbox, seabass::testing::titled(w.rekordboxPlaylists), 14204, stickRelative, lowerKey);
    b.marksOwnAdditions = true;
    return b;
}

// Every rename the plan holds, a conflict's two choices included, names the
// playlist it was read as: the save goes by that id, and without one by the
// path alone, where another playlist may be by then (#324).
void assertRenamesCarryIds(EngineUpdateInput in)
{
    std::map<std::string, std::vector<std::int64_t>> idsAt;
    std::int64_t next = 1000;
    for (auto &playlist : in.enginePlaylists) {
        if (playlist.id == 0) {
            playlist.id = next++;
        }
        idsAt[playlist.path].push_back(playlist.id);
    }
    const auto proposal = EngineUpdatePlanner::plan(in);
    const auto check = [&](const PlaylistRename &rename) {
        // fromPath is the path after the plan's earlier renames, so the list
        // may not have it.
        const auto at = idsAt.find(rename.fromPath);
        const bool right = rename.engineId != 0
            && (at == idsAt.end() || at->second == std::vector<std::int64_t>{rename.engineId});
        if (!right) {
            std::cerr << "FAIL: the rename of \"" << rename.fromPath << "\" to \"" << rename.toPath
                      << "\" carries the id " << rename.engineId << "\n";
        }
        assert(right);
    };
    for (const auto &rename : proposal.playlistsToRename) {
        check(rename);
    }
    for (const auto &conflict : proposal.conflicts) {
        for (const auto *choice : {&conflict.rekordboxChoice, &conflict.engineChoice}) {
            for (const auto &edit : *choice) {
                if (const auto *rename = std::get_if<PlaylistRename>(&edit)) {
                    check(*rename);
                }
            }
        }
    }
}

EngineUpdateProposal plan(const World &w, std::optional<RekordboxBaseline> baseline, std::size_t tracksLeftOut = 0)
{
    EngineUpdateInput in;
    in.rekordbox = w.rekordbox;
    in.engine = w.engine;
    in.rekordboxPlaylists = w.readerGivesTitles ? seabass::testing::titled(w.rekordboxPlaylists) : w.rekordboxPlaylists;
    in.enginePlaylists = w.enginePlaylists;
    in.baseline = std::move(baseline);
    in.currentSequence = 15132;
    in.enginePdbImportKey = w.importKey;
    in.stickRelativeOf = stickRelative;
    in.pathKeyOf = lowerKey;
    const std::set<std::string> missing = w.missingFiles;
    in.fileExists = [missing](const std::string &relative) { return !missing.count(relative); };
    in.rekordboxTracksLeftOut = tracksLeftOut;
    assertRenamesCarryIds(in);
    return EngineUpdatePlanner::plan(in);
}

// #368: plan() with the genres the companion records and the fold the
// application hands in.
EngineUpdateProposal planGenres(const World &w, std::optional<RekordboxBaseline> baseline, bool recorded,
                                std::map<std::pair<std::string, std::string>, std::string> genres)
{
    EngineUpdateInput in;
    in.rekordbox = w.rekordbox;
    in.engine = w.engine;
    in.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
    in.enginePlaylists = w.enginePlaylists;
    in.baseline = std::move(baseline);
    in.currentSequence = 15132;
    in.enginePdbImportKey = w.importKey;
    in.stickRelativeOf = stickRelative;
    in.pathKeyOf = lowerKey;
    in.genresRecorded = recorded;
    in.recordedGenres = std::move(genres);
    in.foldGenre = [](std::string_view g) { return seabass::application::foldedGenre(g); };
    return EngineUpdatePlanner::plan(in);
}

Track *byKey(std::vector<Track> &tracks, const std::string &key)
{
    for (auto &t : tracks) {
        if (keyOf(t) == key) {
            return &t;
        }
    }
    return nullptr;
}

bool underOrAt(const std::string &path, const std::string &root)
{
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}

std::string movedPath(const std::string &path, const std::string &from, const std::string &to)
{
    return underOrAt(path, from) ? to + path.substr(from.size()) : path;
}

// Applies every checked row, in the staging order of the plan, to the
// World in memory, the way the writers of later steps will to the stick.
// With takeRekordboxChoice, each conflict's rekordbox choice too.
void apply(World &w, const EngineUpdateProposal &p, bool takeRekordboxChoice = false)
{
    // Engine's playlists as ordered key lists.
    std::map<std::string, std::vector<std::string>> lists;
    for (const auto &pl : w.enginePlaylists) {
        if (!pl.folder) {
            lists[pl.path];
        }
    }
    std::map<std::string, std::vector<std::pair<int, std::string>>> entries;
    for (const auto &t : w.engine) {
        for (const auto &m : t.playlists) {
            entries[m.name].emplace_back(m.position, keyOf(t));
        }
    }
    for (auto &[path, list] : entries) {
        std::sort(list.begin(), list.end());
        for (const auto &e : list) {
            lists[path].push_back(e.second);
        }
    }

    std::vector<PlaylistCreate> creates = p.playlistsToCreate;
    std::vector<TrackToAdd> adds = p.tracksToAdd;
    std::vector<PlaylistRename> renames = p.playlistsToRename;
    std::vector<MembershipEdit> members = p.membership;
    std::vector<MetadataEdit> metadata = p.metadataToEngine;
    std::vector<PlaylistDelete> deletes = p.playlistsToDelete;
    std::vector<TrackToRemove> removes = p.tracksToRemove;
    std::vector<MetadataEdit> restores = p.restoresToRekordbox;
    // A track's cue rows first, a conflict's chosen cue row after them:
    // the choice already holds what they write (CueEdit's comment).
    std::vector<CueEdit> cues = p.cuesToEngine;
    cues.insert(cues.end(), p.cuesToRekordbox.begin(), p.cuesToRekordbox.end());
    if (takeRekordboxChoice) {
        for (const auto &c : p.conflicts) {
            for (const auto &edit : c.rekordboxChoice) {
                std::visit(
                    [&](const auto &e) {
                        using T = std::decay_t<decltype(e)>;
                        if constexpr (std::is_same_v<T, PlaylistCreate>) {
                            creates.push_back(e);
                        } else if constexpr (std::is_same_v<T, TrackToAdd>) {
                            adds.push_back(e);
                        } else if constexpr (std::is_same_v<T, PlaylistRename>) {
                            renames.push_back(e);
                        } else if constexpr (std::is_same_v<T, MembershipEdit>) {
                            members.push_back(e);
                        } else if constexpr (std::is_same_v<T, MetadataEdit>) {
                            (e.direction == MetadataEdit::Direction::ToEngine ? metadata : restores).push_back(e);
                        } else if constexpr (std::is_same_v<T, PlaylistDelete>) {
                            deletes.push_back(e);
                        } else if constexpr (std::is_same_v<T, CueEdit>) {
                            cues.push_back(e);
                        } else if constexpr (std::is_same_v<T, AnalysisEdit> || std::is_same_v<T, CueGridMoveEdit>
                                             || std::is_same_v<T, TagEdit>) {
                            // Never a planner's choice: raised beside the plan, or not in these inputs.
                        } else {
                            static_assert(std::is_same_v<T, TrackToRemove>);
                            removes.push_back(e);
                        }
                    },
                    edit);
            }
        }
    }

    // As the page stages them: one that waits for a rename goes after it.
    const auto waits = [&](const PlaylistCreate &c) {
        return std::any_of(renames.begin(), renames.end(), [&](const PlaylistRename &r) {
            const auto &needs = c.header.dependsOn;
            return std::find(needs.begin(), needs.end(), r.header.key) != needs.end();
        });
    };
    const auto create = [&](bool after) {
        for (const auto &c : creates) {
            if (waits(c) != after) {
                continue;
            }
            w.enginePlaylists.push_back(EnginePlaylistInfo{c.path, c.folder, 1});
            if (!c.folder) {
                lists[c.path];
            }
        }
    };
    create(false);
    for (const auto &a : adds) {
        Track t = a.rekordbox;
        t.format = "engine";
        t.sourceId = "new:" + a.pathKey;
        t.playlists.clear();
        w.importKey[t.sourceId] = 0;
        w.engine.push_back(t);
    }
    for (const auto &r : renames) {
        for (auto &pl : w.enginePlaylists) {
            pl.path = movedPath(pl.path, r.fromPath, r.toPath);
        }
        std::map<std::string, std::vector<std::string>> renamed;
        for (auto &[path, list] : lists) {
            renamed[movedPath(path, r.fromPath, r.toPath)] = list;
        }
        lists = renamed;
    }
    create(true);
    for (const auto &m : members) {
        auto &list = lists.at(m.playlistPath);
        if (m.kind == MembershipEdit::Kind::Remove) {
            const auto it = std::find(list.begin(), list.end(), m.pathKey);
            assert(it != list.end());
            list.erase(it);
            continue;
        }
        if (m.afterPathKey.empty()) {
            list.insert(list.begin(), m.pathKey);
        } else {
            const auto it = std::find(list.begin(), list.end(), m.afterPathKey);
            assert(it != list.end());
            list.insert(it + 1, m.pathKey);
        }
    }
    for (const auto &m : metadata) {
        Track *t = byKey(w.engine, m.pathKey);
        assert(t);
        if (m.field == MetadataEdit::Field::Rating) {
            t->rating = m.rating;
        } else {
            t->comment = m.comment;
        }
    }
    for (const auto &d : deletes) {
        std::erase_if(w.enginePlaylists, [&](const EnginePlaylistInfo &pl) { return underOrAt(pl.path, d.path); });
        std::erase_if(lists, [&](const auto &entry) { return underOrAt(entry.first, d.path); });
    }
    for (const auto &r : removes) {
        std::erase_if(w.engine, [&](const Track &t) { return keyOf(t) == r.pathKey; });
        for (auto &[path, list] : lists) {
            std::erase(list, r.pathKey);
        }
    }
    for (const auto &m : restores) {
        Track *t = byKey(w.rekordbox, m.pathKey);
        assert(t);
        t->rating = m.rating;
    }
    for (const auto &c : cues) {
        const bool ontoEngine = c.plan.direction == SyncPlan::Direction::ToB;
        assert(ontoEngine || c.plan.direction == SyncPlan::Direction::ToA);
        Track *t = byKey(ontoEngine ? w.engine : w.rekordbox, c.pathKey);
        assert(t);
        t->cues = c.plan.cuesToApply;
    }

    for (auto &t : w.engine) {
        t.playlists.clear();
    }
    for (const auto &[path, list] : lists) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            Track *t = byKey(w.engine, list[i]);
            assert(t);
            t->playlists.push_back(PlaylistMembership{path, static_cast<int>(i)});
        }
    }
}

std::vector<std::string> engineOrder(const World &w, const std::string &path)
{
    std::vector<std::pair<int, std::string>> entries;
    for (const auto &t : w.engine) {
        for (const auto &m : t.playlists) {
            if (m.name == path) {
                entries.emplace_back(m.position, keyOf(t));
            }
        }
    }
    std::sort(entries.begin(), entries.end());
    std::vector<std::string> out;
    for (const auto &e : entries) {
        out.push_back(e.second);
    }
    return out;
}

using Deps = std::vector<std::string>;

CuePoint hot(int pad, double ms)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Hot;
    c.hotCueNumber = pad;
    c.positionMs = ms;
    return c;
}

CuePoint mem(double ms)
{
    CuePoint c;
    c.positionMs = ms;
    return c;
}

CuePoint hotLoop(int pad, double ms, double endMs)
{
    CuePoint c = hot(pad, ms);
    c.isLoop = true;
    c.loopEndMs = endMs;
    return c;
}

// A pair at 120 BPM: half a beat is 250 ms.
World cuePair(std::vector<CuePoint> rekordboxCues, std::vector<CuePoint> engineCues,
              const std::string &relative = "Music/A.mp3", const std::string &id = "1")
{
    World w;
    w.rekordbox = {rb(id, relative)};
    w.engine = {en("e" + id, relative)};
    w.rekordbox[0].bpm = 120.0;
    w.engine[0].bpm = 120.0;
    w.rekordbox[0].cues = std::move(rekordboxCues);
    w.engine[0].cues = std::move(engineCues);
    w.importKey = {{"e" + id, 14204}};
    return w;
}

void setOrigin(RekordboxBaseline &base, ValueOrigin origin)
{
    for (auto &t : base.tracks) {
        for (auto &c : t.cues) {
            c.origin = origin;
        }
    }
}

// Kind, pad, place and loop end, in order: colour never counts.
bool sameCueList(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].kind != b[i].kind || a[i].hotCueNumber != b[i].hotCueNumber || a[i].positionMs != b[i].positionMs
            || a[i].isLoop != b[i].isLoop || a[i].loopEndMs != b[i].loopEndMs) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> itemKeys(const EngineUpdateItemHeader &h)
{
    std::vector<std::string> keys;
    for (const auto &item : h.cueItems) {
        keys.push_back(item.key);
    }
    return keys;
}

// Every row of a proposal, as the page lists it: header and the row's
// edit, if it has one.
template<typename Fn>
void eachRow(const EngineUpdateProposal &p, Fn &&fn)
{
    const auto all = [&](const auto &rows) {
        for (const auto &row : rows) {
            fn(row.header);
        }
    };
    all(p.playlistsToCreate);
    all(p.tracksToAdd);
    all(p.playlistsToRename);
    all(p.membership);
    all(p.metadataToEngine);
    all(p.cuesToEngine);
    all(p.playlistsToDelete);
    all(p.tracksToRemove);
    all(p.restoresToRekordbox);
    all(p.cuesToRekordbox);
    all(p.conflicts);
    all(p.notAdded);
    all(p.engineOwnKept);
}

// The record a save of the page makes (RekordboxExportSyncController's
// offered, applied and declined, then nextBaseline): every listed key is
// offered; the rows ticked by default are applied, except those under
// `unticked` (a key the DJ unticked, and every row depending on it, as
// the page unticks them); conflicts stay unanswered. The keys the DJ
// unticked are declined at their row's state.
RekordboxBaseline recordAfterSave(const RekordboxBaseline &previous, const World &now, const EngineUpdateProposal &p,
                                  const std::set<std::string> &unticked = {})
{
    std::set<std::string> offered(p.declinedSuppressed.begin(), p.declinedSuppressed.end());
    for (const auto &c : p.conflicts) {
        offered.insert(c.heldWhileOpen.begin(), c.heldWhileOpen.end());  // open, so held
    }
    std::set<std::string> applied;
    std::map<std::string, std::string> declined;
    eachRow(p, [&](const EngineUpdateItemHeader &h) {
        offered.insert(h.key);
        for (const auto &item : h.cueItems) {
            offered.insert(item.key);
        }
    });
    std::set<std::string> off = unticked;
    for (bool grew = true; grew;) {
        grew = false;
        eachRow(p, [&](const EngineUpdateItemHeader &h) {
            for (const auto &dep : h.dependsOn) {
                if (off.count(dep) && off.insert(h.key).second) {
                    grew = true;
                }
            }
        });
    }
    eachRow(p, [&](const EngineUpdateItemHeader &h) {
        if (h.conflict || !h.checkedByDefault) {
            return;
        }
        if (unticked.count(h.key)) {
            declined[h.key] = h.rekordboxState;
            return;
        }
        if (off.count(h.key)) {
            return;
        }
        applied.insert(h.key);
        for (const auto &item : h.cueItems) {
            applied.insert(item.key);
        }
    });
    for (const auto &key : applied) {
        declined.erase(key);
    }
    // As the page records it: who put each item there settled too (#559).
    RekordboxBaseline next = nextBaseline(&previous, now.rekordbox, now.rekordboxPlaylists, 15132, offered, applied,
                                          declined, stickRelative, lowerKey);
    std::map<std::string, std::set<std::string>> engineMembers;
    for (const auto &t : now.engine) {
        for (const auto &membership : t.playlists) {
            engineMembers[membership.name].insert(keyOf(t));
        }
    }
    settleItemOrigins(next, &previous, applied, offered, &engineMembers);
    return next;
}

const BaselinePlaylist *recorded(const RekordboxBaseline &b, std::uint32_t id)
{
    return b.findPlaylist(id);
}

bool hasPlaylist(const World &w, const std::string &path)
{
    return std::any_of(w.enginePlaylists.begin(), w.enginePlaylists.end(),
                       [&](const EnginePlaylistInfo &pl) { return pl.path == path; });
}

// The proposal as a save with `unticked` applies it: without the rows of
// those keys and every row that depends on one (the page's rule, as in
// recordAfterSave).
EngineUpdateProposal tickedOnly(const EngineUpdateProposal &p, const std::set<std::string> &unticked)
{
    std::set<std::string> off = unticked;
    for (bool grew = true; grew;) {
        grew = false;
        eachRow(p, [&](const EngineUpdateItemHeader &h) {
            for (const auto &dep : h.dependsOn) {
                if (off.count(dep) && off.insert(h.key).second) {
                    grew = true;
                }
            }
        });
    }
    EngineUpdateProposal out = p;
    const auto drop = [&](auto &rows) {
        std::erase_if(rows, [&](const auto &row) { return off.count(row.header.key) > 0; });
    };
    drop(out.playlistsToCreate);
    drop(out.tracksToAdd);
    drop(out.playlistsToRename);
    drop(out.membership);
    drop(out.metadataToEngine);
    drop(out.cuesToEngine);
    drop(out.playlistsToDelete);
    drop(out.tracksToRemove);
    drop(out.restoresToRekordbox);
    drop(out.cuesToRekordbox);
    return out;
}

// `p` with the conflict under `key` answered as the page answers it: the
// chosen side's edits become rows of the conflict's key, ticked, and the
// conflict leaves the list.
EngineUpdateProposal answered(const EngineUpdateProposal &p, const std::string &key, bool rekordboxSide)
{
    // A test that answers what was never asked goes on with something else.
    if (std::none_of(p.conflicts.begin(), p.conflicts.end(), [&](const auto &c) { return c.header.key == key; })) {
        std::cerr << "FAIL: nothing asks about " << key << "; " << p.conflicts.size() << " conflict(s)";
        for (const auto &c : p.conflicts) {
            std::cerr << " " << c.header.key;
        }
        std::cerr << "\n";
        assert(false && "the question answered here is on the page");
    }
    EngineUpdateProposal out = p;
    out.conflicts.clear();
    for (const auto &c : p.conflicts) {
        if (c.header.key != key) {
            out.conflicts.push_back(c);
            continue;
        }
        for (EngineUpdateEdit edit : rekordboxSide ? c.rekordboxChoice : c.engineChoice) {
            std::visit(
                [&](auto &e) {
                    using T = std::decay_t<decltype(e)>;
                    // An old item's delete under a reused: key keeps it,
                    // as on the page.
                    if (!parseReusedPlaylistItemKey(e.header.key)) {
                        e.header.key = key;
                    }
                    e.header.checkedByDefault = true;
                    e.header.conflict = false;
                    if constexpr (std::is_same_v<T, PlaylistCreate>) {
                        out.playlistsToCreate.push_back(e);
                    } else if constexpr (std::is_same_v<T, TrackToAdd>) {
                        out.tracksToAdd.push_back(e);
                    } else if constexpr (std::is_same_v<T, PlaylistRename>) {
                        out.playlistsToRename.push_back(e);
                    } else if constexpr (std::is_same_v<T, MembershipEdit>) {
                        out.membership.push_back(e);
                    } else if constexpr (std::is_same_v<T, PlaylistDelete>) {
                        out.playlistsToDelete.push_back(e);
                    } else if constexpr (std::is_same_v<T, TrackToRemove>) {
                        out.tracksToRemove.push_back(e);
                    } else {
                        assert(false && "not a playlist conflict's edit");
                    }
                },
                edit);
        }
    }
    return out;
}

// Every key a record holds in its x lines is of the file's grammar
// (rekordbox_baseline.hpp's itemKey), the grammar Seabass 1.0.1 reads:
// nothing of a plan's own reaches the stick. Who put an item there (#559),
// and that one was left open (#570), have keys of their own, which 1.0.1's
// reader takes as any x line.
bool keysOfTheFileGrammar(const RekordboxBaseline &record)
{
    for (const auto &[key, state] : record.declined) {
        if (!parseItemKey(leftOpenItem(key).value_or(key)) && !isItemOriginKey(key)) {
            std::cerr << "FAIL: the record holds the key \"" << key << "\", outside the file's grammar\n";
            return false;
        }
    }
    return true;
}

}  // namespace

// #559: a track, playlist or playlist entry that Seabass added, and that
// rekordbox's export does not have, is never a ticked removal. Nor anything
// a record cannot say the maker of: a record of a build before #559 says it
// of nothing.
int seabassAdditionsFailures = 0;

void expectAdditions(bool ok, const std::string &what)
{
    if (!ok) {
        ++seabassAdditionsFailures;
        std::cerr << "FAIL #559: " << what << "\n";
    }
}

const EngineUpdateConflict *conflictAbout(const EngineUpdateProposal &p, const std::string &key)
{
    for (const auto &c : p.conflicts) {
        if (c.header.key == key) {
            return &c;
        }
    }
    return nullptr;
}

// Seabass's playlist "Mine" (2) holding A, its track C, and its entry of A in
// rekordbox's "P" (1), on both sides; then rekordbox has none of them.
struct AdditionsStick
{
    World recorded;
    World now;
};

AdditionsStick additionsStick()
{
    AdditionsStick s;
    World &w = s.recorded;
    w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 1}, {"Mine", 0, 2}}), rb("2", "Music/B.mp3", {{"P", 1, 1}}),
                   rb("3", "Music/C.mp3")};
    w.engine = {en("e1", "Music/A.mp3", {{"P", 0}, {"Mine", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                en("e3", "Music/C.mp3")};
    w.rekordboxPlaylists = {{"P", false, 1}, {"Mine", false, 2}};
    w.enginePlaylists = {{"P", false, 1}, {"Mine", false, 1}};
    s.now = w;
    s.now.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3", {{"P", 0, 1}})};
    s.now.rekordbox[0].playlists.clear();
    s.now.rekordboxPlaylists = {{"P", false, 1}};
    return s;
}

void expectAsked(const EngineUpdateProposal &p, const std::string &key, const std::string &text,
                 const std::string &what)
{
    const EngineUpdateConflict *c = conflictAbout(p, key);
    expectAdditions(c != nullptr, what + ": " + key + " is a question");
    if (c) {
        expectAdditions(!c->header.checkedByDefault && c->header.conflict, what + ": " + key + " is unticked");
        expectAdditions(c->header.reasonText == text,
                        what + ": " + key + " says \"" + text + "\", not \"" + c->header.reasonText + "\"");
        expectAdditions(!c->engineSide.empty() && !c->rekordboxSide.empty(), what + ": " + key + " has both answers");
    }
}

// #560: a cue Seabass moved, cleared or took out that rekordbox's export
// brought back from rekordbox's own collection. The record's mark says
// what rekordbox had there (recordSeabassWrites); with it, Engine's cue
// goes back over the old one onto rekordbox, ticked, and a pad never
// holds two cues. Anything else about a cue Seabass wrote is a question.
void testSeabassReplacedCues()
{
    const std::string A = "music/a.mp3";
    const auto rekordboxWrite = [&](RekordboxBaseline &base, std::vector<CuePoint> cues) {
        SeabassWrite write;
        write.pathKey = A;
        write.cues = std::move(cues);
        assert(recordSeabassWrites(base, {write}, {}).empty());
    };
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL #560: " << what << "\n";
            ++failed;
        }
    };
    const auto onePerPad = [](const std::vector<CuePoint> &cues) {
        std::map<int, int> perPad;
        for (const CuePoint &cue : cues) {
            if (cue.kind == CuePoint::Kind::Hot && ++perPad[cue.hotCueNumber] > 1) {
                return false;
            }
        }
        return true;
    };
    // rekordbox had pad 2 at 0:10; Seabass wrote pad 2 at 0:20 from Engine.
    World w = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)});
    RekordboxBaseline base = baselineOf(w);
    rekordboxWrite(base, {hot(1, 5000), hot(2, 20000)});
    expect(base.declined.count("seabass:cue:hot:2:" + A) == 1
               && base.declined.at("seabass:cue:hot:2:" + A) == "replaced 10000",
           "the write marks what rekordbox had on pad 2");
    expect(base.declined.count("seabass:cue:hot:1:" + A) == 0, "a pad the write left alone has no mark");

    // The export brings 0:10 back.
    {
        const auto p = plan(w, base);
        expect(p.cuesToEngine.empty() && p.conflicts.empty(), "moved: nothing goes to Engine, nothing is asked");
        expect(p.cuesToRekordbox.size() == 1, "moved: one write onto rekordbox");
        if (p.cuesToRekordbox.size() == 1) {
            const auto &c = p.cuesToRekordbox[0];
            expect(c.header.checkedByDefault && !c.header.conflict, "moved: ticked");
            expect(c.header.reason == EngineUpdateReason::ExportBroughtBack, "moved: its reason");
            expect(c.header.reasonText
                       == "rekordbox's export brought back pad 2 at 0:10.000; Seabass had moved it to 0:20.000",
                   "moved: the row says it, got \"" + c.header.reasonText + "\"");
            expect(c.plan.direction == SyncPlan::Direction::ToA, "moved: onto rekordbox");
            expect(sameCueList(c.plan.cuesToApply, {hot(1, 5000), hot(2, 20000)}) && onePerPad(c.plan.cuesToApply),
                   "moved: pad 2 holds Engine's cue alone");
            World after = w;
            apply(after, p);
            RekordboxBaseline next = base;
            rekordboxWrite(next, c.plan.cuesToApply);
            expect(plan(after, next).empty(), "moved: nothing left after the write");
            expect(next.declined.count("seabass:cue:hot:2:" + A) == 1
                       && next.declined.at("seabass:cue:hot:2:" + A) == "replaced 10000",
                   "moved: the mark stays for the next export");
        }
    }

    // Two edits in a row: 0:10, 0:20, 0:30. The mark keeps rekordbox's 0:10.
    {
        RekordboxBaseline twice = base;
        rekordboxWrite(twice, {hot(1, 5000), hot(2, 30000)});
        expect(twice.declined.at("seabass:cue:hot:2:" + A) == "replaced 10000", "twice: rekordbox's 0:10 is kept");
        World w2 = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 30000)});
        const auto p = plan(w2, twice);
        expect(p.cuesToRekordbox.size() == 1 && p.conflicts.empty() && p.cuesToEngine.empty(),
               "twice: Engine's 0:30 goes onto rekordbox");
        if (p.cuesToRekordbox.size() == 1) {
            expect(p.cuesToRekordbox[0].header.reasonText
                       == "rekordbox's export brought back pad 2 at 0:10.000; Seabass had moved it to 0:30.000",
                   "twice: the row says 0:30");
            expect(sameCueList(p.cuesToRekordbox[0].plan.cuesToApply, {hot(1, 5000), hot(2, 30000)}),
                   "twice: one cue on pad 2");
        }
        // Seabass writes 0:10 back itself: the mark goes.
        RekordboxBaseline back = twice;
        rekordboxWrite(back, {hot(1, 5000), hot(2, 10000)});
        expect(back.declined.count("seabass:cue:hot:2:" + A) == 0, "putting rekordbox's cue back takes the mark");
    }

    // At a third place: a question, unticked, never a write by itself.
    {
        World w3 = w;
        w3.rekordbox[0].cues = {hot(1, 5000), hot(2, 40000)};
        const auto p = plan(w3, base);
        expect(p.cuesToEngine.empty() && p.cuesToRekordbox.empty() && p.conflicts.size() == 1,
               "third place: one question");
        if (p.conflicts.size() == 1) {
            const auto &c = p.conflicts[0];
            expect(!c.header.checkedByDefault && c.header.conflict, "third place: unticked");
            expect(c.header.reasonText
                       == "rekordbox has pad 2 at 0:40.000; Seabass had moved it to 0:20.000 from 0:10.000",
                   "third place: the question says it, got \"" + c.header.reasonText + "\"");
            expect(c.rekordboxSide == "Set pad 2 in Engine DJ to 0:40.000, rekordbox's position"
                       && c.engineSide == "Keep pad 2 in Engine DJ at 0:20.000 and write it onto rekordbox",
                   "third place: the two buttons");
            expect(c.engineChoice.size() == 1, "third place: Engine's way writes onto rekordbox");
            if (c.engineChoice.size() == 1) {
                const auto &choice = std::get<CueEdit>(c.engineChoice[0]);
                expect(choice.plan.direction == SyncPlan::Direction::ToA
                           && sameCueList(choice.plan.cuesToApply, {hot(1, 5000), hot(2, 20000)})
                           && onePerPad(choice.plan.cuesToApply),
                       "third place: Engine's way leaves one cue on pad 2");
            }
        }
    }

    // Cleared in Seabass: rekordbox had pad 2, the write left it empty.
    {
        World wc = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000)});
        RekordboxBaseline cleared = baselineOf(wc);
        rekordboxWrite(cleared, {hot(1, 5000)});
        expect(cleared.declined.count("seabass:cue:hot:2:" + A) == 1, "cleared: marked");
        const auto p = plan(wc, cleared);
        expect(p.cuesToEngine.empty() && p.conflicts.empty() && p.cuesToRekordbox.size() == 1,
               "cleared: one write onto rekordbox");
        if (p.cuesToRekordbox.size() == 1) {
            const auto &c = p.cuesToRekordbox[0];
            expect(c.header.checkedByDefault && c.header.reason == EngineUpdateReason::ExportBroughtBack,
                   "cleared: ticked");
            expect(c.header.reasonText == "rekordbox's export brought back pad 2 at 0:10.000; Seabass had cleared it",
                   "cleared: the row says it, got \"" + c.header.reasonText + "\"");
            expect(sameCueList(c.plan.cuesToApply, {hot(1, 5000)}), "cleared: pad 2 stays empty on rekordbox");
        }
    }

    // A memory cue Seabass took out, brought back.
    {
        World wm = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)});
        RekordboxBaseline removed = baselineOf(wm);
        rekordboxWrite(removed, {hot(1, 5000)});
        expect(removed.declined.count("seabass:cue:memory:60000:" + A) == 1
                   && removed.declined.at("seabass:cue:memory:60000:" + A) == "replaced 60000",
               "memory: marked");
        const auto p = plan(wm, removed);
        expect(p.cuesToEngine.empty() && p.conflicts.empty() && p.cuesToRekordbox.size() == 1,
               "memory: one write onto rekordbox, nothing to Engine");
        if (p.cuesToRekordbox.size() == 1) {
            const auto &c = p.cuesToRekordbox[0];
            expect(c.header.checkedByDefault && c.header.reason == EngineUpdateReason::ExportBroughtBack,
                   "memory: ticked");
            expect(c.header.reasonText
                       == "rekordbox's export brought back the memory cue at 1:00.000; Seabass had removed it",
                   "memory: the row says it, got \"" + c.header.reasonText + "\"");
            expect(sameCueList(c.plan.cuesToApply, {hot(1, 5000)}), "memory: the memory cue goes from rekordbox");
        }
    }

    // A cue Seabass wrote, no mark (a record from before #560): rekordbox
    // moving it is a question, never a tick.
    {
        World wn = cuePair({hot(1, 5000), hot(2, 20000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline unmarked = baselineOf(wn);
        setOrigin(unmarked, ValueOrigin::Seabass);
        wn.rekordbox[0].cues = {hot(1, 5000), hot(2, 10000)};
        const auto p = plan(wn, unmarked);
        expect(p.cuesToEngine.empty() && p.cuesToRekordbox.empty() && p.conflicts.size() == 1,
               "no mark: one question");
        if (p.conflicts.size() == 1) {
            const auto &c = p.conflicts[0];
            expect(!c.header.checkedByDefault && c.header.reason == EngineUpdateReason::OriginUnknown,
                   "no mark: unticked");
            expect(c.header.reasonText
                       == "rekordbox has pad 2 at 0:10.000, where Seabass had written 0:20.000, and nothing recorded "
                          "what rekordbox had there before",
                   "no mark: the question says it, got \"" + c.header.reasonText + "\"");
            expect(c.engineChoice.size() == 1
                       && onePerPad(std::get<CueEdit>(c.engineChoice[0]).plan.cuesToApply),
                   "no mark: Engine's way leaves one cue on pad 2");
        }
        // rekordbox's own cue moved in rekordbox: today's tick.
        setOrigin(unmarked, ValueOrigin::Rekordbox);
        const auto own = plan(wn, unmarked);
        expect(own.cuesToEngine.size() == 1 && own.cuesToEngine[0].header.checkedByDefault && own.conflicts.empty(),
               "rekordbox's own cue moved is still ticked to Engine");
    }

    // The marks go on into the next record, but not for a cue the save
    // applied: there the DJ took a side.
    {
        RekordboxBaseline next = baselineOf(w);
        settleItemOrigins(next, &base, {}, {}, nullptr);
        expect(next.declined.count("seabass:cue:hot:2:" + A) == 1, "settle carries a cue mark");
        RekordboxBaseline answered = baselineOf(w);
        settleItemOrigins(answered, &base, {"cue:hot:2:" + A}, {}, nullptr);
        expect(answered.declined.count("seabass:cue:hot:2:" + A) == 0, "settle drops the mark of an applied cue");
    }
    // With #549's names (#560 review): a question says which name typed in
    // Engine rekordbox's way takes; Engine's way carries Engine's name onto
    // rekordbox; and after the save that writes it, the pad is Seabass's
    // and rekordbox's cue there is marked, so the next export that brings
    // it back again is the same tick, never a question.
    {
        const auto named = [](CuePoint cue, const std::string &name) {
            cue.comment = name;
            return cue;
        };
        const auto nameOn = [](const std::vector<CuePoint> &cues, int pad) {
            for (const CuePoint &cue : cues) {
                if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
                    return cue.comment;
                }
            }
            return std::string("no cue");
        };
        const auto originOn = [&](const RekordboxBaseline &record, int pad) {
            const BaselineTrack *row = record.findTrack(A);
            if (row) {
                for (const BaselineCue &cue : row->cues) {
                    if (cue.cue.kind == CuePoint::Kind::Hot && cue.cue.hotCueNumber == pad) {
                        return cue.origin == ValueOrigin::Seabass ? std::string("Seabass")
                            : cue.origin == ValueOrigin::Unknown  ? std::string("unknown")
                                                                  : std::string("rekordbox");
                    }
                }
            }
            return std::string("no cue");
        };
        const CuePoint drop = named(hot(2, 20000), "Drop");

        // Brought back: Engine's cue goes onto rekordbox with its name.
        World wb = cuePair({hot(1, 5000), named(hot(2, 10000), "Theirs")}, {hot(1, 5000), drop});
        RekordboxBaseline marked = baselineOf(cuePair({hot(1, 5000), named(hot(2, 10000), "Theirs")}, {hot(1, 5000), drop}));
        rekordboxWrite(marked, {hot(1, 5000), drop});
        {
            const auto p = plan(wb, marked);
            expect(p.cuesToRekordbox.size() == 1 && p.conflicts.empty(), "names, brought back: one write");
            if (p.cuesToRekordbox.size() == 1) {
                const auto &c = p.cuesToRekordbox[0];
                expect(nameOn(c.plan.cuesToApply, 2) == "Drop",
                       "names, brought back: Engine's name goes onto rekordbox, got " + nameOn(c.plan.cuesToApply, 2));
                expect(c.header.reasonText.find("name") == std::string::npos,
                       "names, brought back: no name of Engine's goes, got \"" + c.header.reasonText + "\"");
            }
        }

        // At a third place, named in rekordbox: rekordbox's way renames
        // Engine's "Drop", and the question says so.
        World wq = cuePair({hot(1, 5000), named(hot(2, 40000), "Theirs")}, {hot(1, 5000), drop});
        const auto p = plan(wq, marked);
        expect(p.conflicts.size() == 1 && p.cuesToRekordbox.empty() && p.cuesToEngine.empty(), "names, question: one");
        if (p.conflicts.size() == 1) {
            const auto &c = p.conflicts[0];
            const std::string said = "rekordbox has pad 2 at 0:40.000; Seabass had moved it to 0:20.000 from 0:10.000; "
                                     "if you pick rekordbox's, its name in Engine DJ, \"Drop\", becomes \"Theirs\"";
            expect(c.header.reasonText == said, "names, question: the typed name that goes is named, got \""
                                                    + c.header.reasonText + "\"");
            expect(c.engineChoice.size() == 1, "names, question: Engine's way writes onto rekordbox");
            if (c.engineChoice.size() == 1) {
                const auto &choice = std::get<CueEdit>(c.engineChoice[0]);
                expect(nameOn(choice.plan.cuesToApply, 2) == "Drop",
                       "names, question: Engine's way carries Engine's name, got "
                           + nameOn(choice.plan.cuesToApply, 2));

                // Answered Engine's way and saved: the page's record (the
                // cue applied), then the save's write onto rekordbox.
                const std::set<std::string> applied = {"cue:hot:2:" + A};
                RekordboxBaseline next = nextBaseline(&marked, wq.rekordbox, wq.rekordboxPlaylists, 15132, {},
                                                      applied, {}, stickRelative, lowerKey);
                settleItemOrigins(next, &marked, applied, {}, nullptr);
                rekordboxWrite(next, choice.plan.cuesToApply);
                expect(originOn(next, 2) == "Seabass",
                       "names, question: after the save pad 2 is Seabass's, got " + originOn(next, 2));
                expect(next.declined.count("seabass:cue:hot:2:" + A) == 1
                           && next.declined.at("seabass:cue:hot:2:" + A) == "replaced 40000",
                       "names, question: rekordbox's cue at 0:40 is marked");
                const auto again = plan(wq, next);
                expect(again.conflicts.empty() && again.cuesToEngine.empty() && again.cuesToRekordbox.size() == 1
                           && again.cuesToRekordbox[0].header.checkedByDefault,
                       "names, question: the next export bringing 0:40 back is a tick, not a question");
                if (again.cuesToRekordbox.size() == 1) {
                    expect(nameOn(again.cuesToRekordbox[0].plan.cuesToApply, 2) == "Drop",
                           "names, question: and carries \"Drop\" again");
                }
                // The mark gone (Seabass writes rekordbox's cue itself): the
                // pad stays Seabass's.
                RekordboxBaseline back = next;
                rekordboxWrite(back, {hot(1, 5000), named(hot(2, 40000), "Theirs")});
                expect(back.declined.count("seabass:cue:hot:2:" + A) == 0 && originOn(back, 2) == "Seabass",
                       "names, question: without the mark pad 2 is still Seabass's, got " + originOn(back, 2));
                RekordboxBaseline after = nextBaseline(&back, wq.rekordbox, wq.rekordboxPlaylists, 15133, {}, {}, {},
                                                       stickRelative, lowerKey);
                settleItemOrigins(after, &back, {}, {}, nullptr);
                expect(originOn(after, 2) == "Seabass",
                       "names, question: and the next record keeps it Seabass's, got " + originOn(after, 2));
            }
        }
    }
    assert(failed == 0);
    std::cout << "cues Seabass replaced that rekordbox's export brought back (#560) OK\n";
}

// #560 review round 3: a save that stops keeps the marks it would have
// dropped; a write records as Seabass's only the cues it changed, and
// leaves a pad still asked about as the record had it; "brought back"
// means the same place within a millisecond, anything else is asked; a
// mark both libraries settled goes; and two texts.
void testSeabassReplacedCuesRound3()
{
    const std::string A = "music/a.mp3";
    const std::string pad2 = "cue:hot:2:" + A;
    const std::string pad3 = "cue:hot:3:" + A;
    const std::string mem60 = "cue:memory:60000:" + A;
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL #560 round 3: " << what << "\n";
            ++failed;
        }
    };
    const auto write = [&](RekordboxBaseline &base, std::vector<CuePoint> cues, const std::set<std::string> &left) {
        SeabassWrite w;
        w.pathKey = A;
        w.cues = std::move(cues);
        assert(recordSeabassWrites(base, {w}, left).empty());
    };
    const auto originOn = [&](const RekordboxBaseline &record, int pad) {
        if (const BaselineTrack *row = record.findTrack(A)) {
            for (const BaselineCue &cue : row->cues) {
                if (cue.cue.kind == CuePoint::Kind::Hot && cue.cue.hotCueNumber == pad) {
                    return cue.origin == ValueOrigin::Seabass ? std::string("Seabass")
                        : cue.origin == ValueOrigin::Unknown  ? std::string("unknown")
                                                              : std::string("rekordbox");
                }
            }
        }
        return std::string("no cue");
    };
    const auto rows = [](const EngineUpdateProposal &p) {
        std::string text;
        for (const auto &c : p.cuesToEngine) {
            text += " [to Engine" + std::string(c.header.checkedByDefault ? ", ticked: " : ": ") + c.header.reasonText + "]";
        }
        for (const auto &c : p.cuesToRekordbox) {
            text += " [to rekordbox" + std::string(c.header.checkedByDefault ? ", ticked: " : ": ") + c.header.reasonText
                + "]";
        }
        for (const auto &c : p.conflicts) {
            text += " [asked: " + c.header.reasonText + "]";
        }
        return text.empty() ? std::string(" nothing") : text;
    };
    const auto broughtBackTicked = [](const EngineUpdateProposal &p) {
        return p.cuesToEngine.empty() && p.conflicts.empty() && p.cuesToRekordbox.size() == 1
            && p.cuesToRekordbox[0].header.checkedByDefault
            && p.cuesToRekordbox[0].header.reason == EngineUpdateReason::ExportBroughtBack;
    };

    // MUST 1: the page stages the brought-back row, the save stops before
    // it lands (keepPreviousItems, as RecordRekordboxBaselineChange does):
    // the mark is back, and the next Sync makes the same ticked row.
    for (const bool memory : {false, true}) {
        const std::string what = memory ? "stopped save, removed memory cue: " : "stopped save, cleared pad: ";
        const std::string key = memory ? mem60 : pad2;
        World w = memory ? cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)})
                         : cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000)});
        RekordboxBaseline base = baselineOf(w);
        write(base, {hot(1, 5000)}, {});
        expect(base.declined.count("seabass:" + key) == 1, what + "marked");
        expect(broughtBackTicked(plan(w, base)), what + "the export bringing it back is ticked, got" + rows(plan(w, base)));
        const std::set<std::string> applied = {key};
        RekordboxBaseline next =
            nextBaseline(&base, w.rekordbox, w.rekordboxPlaylists, 15132, applied, applied, {}, stickRelative, lowerKey);
        settleItemOrigins(next, &base, applied, applied, nullptr);
        keepPreviousItems(next, &base, applied);
        expect(next.declined.count("seabass:" + key) == 1
                   && next.declined.at("seabass:" + key) == base.declined.at("seabass:" + key),
               what + "the record keeps the mark");
        const auto again = plan(w, next);
        expect(broughtBackTicked(again), what + "the next Sync is the same ticked row, got" + rows(again));
    }
    // A key without a mark before has none after a stopped save either.
    {
        World w = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline base = baselineOf(w);
        RekordboxBaseline next = base;
        next.declined["seabass:" + pad2] = "replaced 10000";
        keepPreviousItems(next, &base, {pad2});
        expect(next.declined.count("seabass:" + pad2) == 0, "stopped save: a mark previous lacked goes");
    }

    // SHOULD 2a: pad 1 is rekordbox's own, Seabass writes pad 2; then the
    // DJ moves pad 1 in rekordbox: rekordbox's change, ticked to Engine.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline base = baselineOf(recorded);
        setOrigin(base, ValueOrigin::Rekordbox);
        write(base, {hot(1, 5000), hot(2, 20000)}, {});
        expect(originOn(base, 1) == "rekordbox", "untouched pad 1 keeps rekordbox's origin, got " + originOn(base, 1));
        expect(originOn(base, 2) == "Seabass", "written pad 2 is Seabass's, got " + originOn(base, 2));
        World w = cuePair({hot(1, 7000), hot(2, 20000)}, {hot(1, 5000), hot(2, 20000)});
        const auto p = plan(w, base);
        expect(p.conflicts.empty() && p.cuesToEngine.size() == 1 && p.cuesToEngine[0].header.checkedByDefault,
               "rekordbox moving its own pad 1 is ticked to Engine, got" + rows(p));
    }

    // SHOULD 2b: pad 2 brought back (ticked), pad 3 asked. Saved with the
    // ticked row only: pad 3 keeps its recorded value and mark, and is
    // asked again.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000), hot(3, 30000)},
                                 {hot(1, 5000), hot(2, 20000), hot(3, 35000)});
        RekordboxBaseline base = baselineOf(recorded);
        write(base, {hot(1, 5000), hot(2, 20000), hot(3, 35000)}, {});
        World w = cuePair({hot(1, 5000), hot(2, 10000), hot(3, 40000)}, {hot(1, 5000), hot(2, 20000), hot(3, 35000)});
        const auto p = plan(w, base);
        expect(p.cuesToRekordbox.size() == 1 && p.cuesToRekordbox[0].header.checkedByDefault && p.conflicts.size() == 1,
               "open pad: pad 2 ticked, pad 3 asked, got" + rows(p));
        if (p.cuesToRekordbox.size() == 1 && p.conflicts.size() == 1) {
            const std::set<std::string> offered = {pad2, pad3};
            const std::set<std::string> applied = {pad2};
            RekordboxBaseline next =
                nextBaseline(&base, w.rekordbox, w.rekordboxPlaylists, 15132, offered, applied, {}, stickRelative, lowerKey);
            settleItemOrigins(next, &base, applied, offered, nullptr);
            write(next, p.cuesToRekordbox[0].plan.cuesToApply, {pad3});
            const BaselineTrack *row = next.findTrack(A);
            bool at35 = false;
            for (const BaselineCue &cue : row->cues) {
                at35 = at35 || (cue.cue.kind == CuePoint::Kind::Hot && cue.cue.hotCueNumber == 3 && cue.cue.positionMs == 35000);
            }
            expect(at35, "open pad: the record keeps pad 3 at 0:35.000");
            expect(next.declined.count("seabass:" + pad3) == 1 && next.declined.at("seabass:" + pad3) == "replaced 30000",
                   "open pad: pad 3's mark is the recorded one");
            World after = w;
            after.rekordbox[0].cues = p.cuesToRekordbox[0].plan.cuesToApply;
            const auto again = plan(after, next);
            expect(again.conflicts.size() == 1 && again.conflicts[0].header.reasonText.find("pad 3") != std::string::npos,
                   "open pad: pad 3 is asked again, got" + rows(again));
        }
    }

    // SHOULD 3: rekordbox's pad 2 100 ms from where the mark says, and a
    // memory cue 100 ms from a removed one: asked, never ticked.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline base = baselineOf(recorded);
        write(base, {hot(1, 5000), hot(2, 20000)}, {});
        World nudged = cuePair({hot(1, 5000), hot(2, 10100)}, {hot(1, 5000), hot(2, 20000)});
        const auto p = plan(nudged, base);
        expect(p.cuesToRekordbox.empty() && p.cuesToEngine.empty() && p.conflicts.size() == 1,
               "nudged pad: one question, got" + rows(p));
        World exact = cuePair({hot(1, 5000), hot(2, 10000.4)}, {hot(1, 5000), hot(2, 20000)});
        expect(broughtBackTicked(plan(exact, base)), "within a millisecond: ticked, got" + rows(plan(exact, base)));

        World wm = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)});
        RekordboxBaseline removed = baselineOf(wm);
        write(removed, {hot(1, 5000)}, {});
        World nearMem = cuePair({hot(1, 5000), mem(60100)}, {hot(1, 5000)});
        const auto m = plan(nearMem, removed);
        expect(m.cuesToRekordbox.empty() && m.cuesToEngine.empty() && m.conflicts.size() == 1,
               "memory cue near a removed one: one question, got" + rows(m));
        if (m.conflicts.size() == 1) {
            expect(!m.conflicts[0].rekordboxChoice.empty() && !m.conflicts[0].engineChoice.empty(),
                   "memory cue near a removed one: both answers write");
        }
    }

    // Minor 4: both libraries hold the cue the mark names: it goes.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline base = baselineOf(recorded);
        write(base, {hot(1, 5000), hot(2, 20000)}, {});
        World level = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 10000)});
        const auto p = plan(level, base);
        expect(std::find(p.cueMarksSettled.begin(), p.cueMarksSettled.end(), pad2) != p.cueMarksSettled.end(),
               "settled pad: the plan names the mark");
        World wm = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)});
        RekordboxBaseline removed = baselineOf(wm);
        write(removed, {hot(1, 5000)}, {});
        // Engine holds it on a pad of its own.
        World levelMem = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000), hot(2, 60000)});
        const auto m = plan(levelMem, removed);
        expect(std::find(m.cueMarksSettled.begin(), m.cueMarksSettled.end(), mem60) != m.cueMarksSettled.end(),
               "settled memory cue: the plan names the mark");
        RekordboxBaseline next = base;
        dropSettledCueMarks(next, {pad2});
        expect(next.declined.count("seabass:" + pad2) == 0, "settled pad: the record drops the mark");
    }

    // Minor 5: a cue made a loop is said so; Engine's way of several pads
    // asked writes them onto rekordbox, not only "the ones rekordbox lacks".
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hotLoop(2, 10000, 14000)});
        RekordboxBaseline base = baselineOf(recorded);
        write(base, {hot(1, 5000), hotLoop(2, 10000, 14000)}, {});
        const auto p = plan(recorded, base);
        expect(p.cuesToRekordbox.size() == 1
                   && p.cuesToRekordbox[0].header.reasonText
                          == "rekordbox's export brought back pad 2 at 0:10.000; Seabass had made it a loop at 0:10.000",
               "made a loop: the row says it, got" + rows(p));

        World two = cuePair({hot(1, 5000), hot(2, 10000), hot(3, 30000)}, {hot(1, 5000), hot(2, 20000), hot(3, 35000)});
        RekordboxBaseline both = baselineOf(two);
        write(both, {hot(1, 5000), hot(2, 20000), hot(3, 35000)}, {});
        World asked = cuePair({hot(1, 5000), hot(2, 12000), hot(3, 40000)}, {hot(1, 5000), hot(2, 20000), hot(3, 35000)});
        const auto q = plan(asked, both);
        expect(q.conflicts.size() == 1
                   && q.conflicts[0].engineSide == "Keep these 2 cues in Engine DJ and write them onto rekordbox",
               "two pads asked: Engine's button, got \"" + (q.conflicts.empty() ? std::string() : q.conflicts[0].engineSide)
                   + "\"");
    }
    // 1.0 port review: settleItemOrigins drops only the origin keys it
    // knows; a key of a newer build and a cue mark go on as they were.
    {
        World w = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000)});
        RekordboxBaseline previous = baselineOf(w);
        write(previous, {hot(1, 5000)}, {});
        previous.declined["seabass:later:thing:" + A] = "from a newer build";
        previous.declined["seabass-unknown:later:7"] = "also";
        RekordboxBaseline next = baselineOf(w);
        next.declined["seabass:later:own:" + A] = "next's own";
        settleItemOrigins(next, &previous, {}, {}, nullptr);
        expect(next.declined.count("seabass:later:thing:" + A) == 1
                   && next.declined.at("seabass:later:thing:" + A) == "from a newer build",
               "settle carries a seabass: key it does not know");
        expect(next.declined.count("seabass-unknown:later:7") == 1, "settle carries a seabass-unknown: key it does not know");
        expect(next.declined.count("seabass:later:own:" + A) == 1, "settle leaves next's own unknown key alone");
        expect(next.declined.count("seabass:" + pad2) == 1, "settle carries the cue mark beside them");
    }
    // Round 3b, MUST 1b: the track goes from rekordbox and the save stops
    // before its removal lands: the track comes back with its cue marks,
    // and the export that brings it back with the old cue is the ticked row.
    {
        World w = cuePair({hot(1, 5000), hot(2, 10000)}, {hot(1, 5000)});
        RekordboxBaseline base = baselineOf(w);
        write(base, {hot(1, 5000)}, {});
        const std::string trackKey = trackItemKey(A);
        const std::set<std::string> applied = {trackKey};
        RekordboxBaseline next = nextBaseline(&base, {}, {}, 15132, applied, applied, {}, stickRelative, lowerKey);
        settleItemOrigins(next, &base, applied, applied, nullptr);
        keepPreviousItems(next, &base, applied);
        expect(next.findTrack(A) != nullptr, "stopped removal: the track is back");
        expect(next.declined.count("seabass:" + pad2) == 1, "stopped removal: the cue mark is back with it");
        const auto again = plan(w, next);
        expect(broughtBackTicked(again), "stopped removal: the export bringing pad 2 back is ticked, got" + rows(again));
    }

    // SHOULD 2c: a Browse cue edit writes rekordbox's whole set. What it
    // left as rekordbox had it, where that differed from the record, stays
    // as the record had it, with its mark.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000), hot(3, 30000)},
                                 {hot(1, 5000), hot(2, 20000), hot(3, 30000)});
        RekordboxBaseline base = baselineOf(recorded);
        setOrigin(base, ValueOrigin::Rekordbox);
        write(base, {hot(1, 5000), hot(2, 20000), hot(3, 30000)}, {});
        // The export brought pad 2 back, the DJ moved pad 3 in rekordbox;
        // then pad 1 is set in Browse.
        SeabassWrite browse;
        browse.pathKey = A;
        browse.cuesBefore = std::vector<CuePoint>{hot(1, 5000), hot(2, 10000), hot(3, 33000)};
        browse.cues = std::vector<CuePoint>{hot(1, 6000), hot(2, 10000), hot(3, 33000)};
        RekordboxBaseline after = base;
        assert(recordSeabassWrites(after, {browse}, {}).empty());
        const auto placeOn = [&](int pad) {
            for (const BaselineCue &cue : after.findTrack(A)->cues) {
                if (cue.cue.kind == CuePoint::Kind::Hot && cue.cue.hotCueNumber == pad) {
                    return cue.cue.positionMs;
                }
            }
            return -1.0;
        };
        expect(placeOn(1) == 6000 && originOn(after, 1) == "Seabass", "Browse: pad 1 is the edit, Seabass's");
        expect(placeOn(2) == 20000 && after.declined.count("seabass:" + pad2) == 1
                   && after.declined.at("seabass:" + pad2) == "replaced 10000",
               "Browse: pad 2 stays as recorded, with its mark");
        expect(placeOn(3) == 30000 && originOn(after, 3) == "rekordbox", "Browse: pad 3 stays as recorded, rekordbox's");
        World now = cuePair({hot(1, 6000), hot(2, 10000), hot(3, 33000)}, {hot(1, 6000), hot(2, 20000), hot(3, 30000)});
        const auto p = plan(now, after);
        expect(p.cuesToRekordbox.size() == 1 && p.cuesToRekordbox[0].header.checkedByDefault
                   && p.cuesToEngine.size() == 1 && p.cuesToEngine[0].header.checkedByDefault && p.conflicts.empty(),
               "Browse: the next Sync ticks pad 2 back and pad 3 to Engine, got" + rows(p));
    }

    // Round 4: Sync Cue Points onto rekordbox keeps rekordbox's memory
    // cues, one an export brought back too. With the cues rekordbox had
    // before (SyncPlanChange's cuesBefore), the record leaves it out and
    // keeps its mark, so the next Sync still offers it.
    {
        World wm = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)});
        RekordboxBaseline removed = baselineOf(wm);
        write(removed, {hot(1, 5000)}, {});
        SeabassWrite sync;
        sync.pathKey = A;
        sync.cuesBefore = std::vector<CuePoint>{hot(1, 5000), mem(60000)};
        sync.cues = std::vector<CuePoint>{hot(1, 5000), hot(2, 9000), mem(60000)};
        assert(recordSeabassWrites(removed, {sync}, {}).empty());
        expect(removed.declined.count("seabass:" + mem60) == 1, "Sync Cue Points: the memory cue's mark stays");
        World now = cuePair({hot(1, 5000), hot(2, 9000), mem(60000)}, {hot(1, 5000), hot(2, 9000)});
        expect(broughtBackTicked(plan(now, removed)),
               "Sync Cue Points: the next Sync still brings it up, got" + rows(plan(now, removed)));
    }

    // SHOULD 4b: a memory cue Seabass removed comes back in rekordbox. Near
    // Engine's cue point, or with Engine's pads full, Engine does not hold
    // it: the row is made and the mark stays.
    {
        World wm = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000)});
        RekordboxBaseline removed = baselineOf(wm);
        write(removed, {hot(1, 5000)}, {});
        const CuePoint mainCue = mem(60100);  // Engine's cue point: its one cue off the pads
        World nearMain = cuePair({hot(1, 5000), mem(60000)}, {hot(1, 5000), mainCue});
        const auto m = plan(nearMain, removed);
        expect(broughtBackTicked(m), "near Engine's cue point: brought back, ticked, got" + rows(m));
        expect(std::find(m.cueMarksSettled.begin(), m.cueMarksSettled.end(), mem60) == m.cueMarksSettled.end(),
               "near Engine's cue point: the mark is not settled");
        std::vector<CuePoint> full;
        for (int pad = 1; pad <= 8; ++pad) {
            full.push_back(hot(pad, 5000.0 * pad));
        }
        std::vector<CuePoint> rFull = full;
        rFull.push_back(mem(60000));
        World padsFull = cuePair(rFull, full);
        RekordboxBaseline fullBase = baselineOf(cuePair(rFull, full));
        write(fullBase, full, {});
        const auto f = plan(padsFull, fullBase);
        expect(broughtBackTicked(f), "Engine's pads full: brought back, ticked, got" + rows(f));
        expect(std::find(f.cueMarksSettled.begin(), f.cueMarksSettled.end(), mem60) == f.cueMarksSettled.end(),
               "Engine's pads full: the mark is not settled");
    }

    // SHOULD 5b: Engine's button says what it does: a pad both changed is
    // not written, a memory cue near a removed one goes from rekordbox.
    {
        World recorded = cuePair({hot(1, 5000), hot(2, 10000), hot(3, 30000)},
                                 {hot(1, 5000), hot(2, 20000), hot(3, 30000)});
        RekordboxBaseline base = baselineOf(recorded);
        setOrigin(base, ValueOrigin::Rekordbox);
        write(base, {hot(1, 5000), hot(2, 20000), hot(3, 30000)}, {});
        World both = cuePair({hot(1, 5000), hot(2, 12000), hot(3, 33000)}, {hot(1, 5000), hot(2, 20000), hot(3, 36000)});
        const auto q = plan(both, base);
        expect(q.conflicts.size() == 1
                   && q.conflicts[0].engineSide == "Keep these 2 cues in Engine DJ and write 1 of them onto rekordbox",
               "pad asked and pad both changed: Engine's button, got \""
                   + (q.conflicts.empty() ? std::string() : q.conflicts[0].engineSide) + "\"");

        World wm = cuePair({hot(1, 5000), hot(2, 10000), mem(60000)}, {hot(1, 5000), hot(2, 20000)});
        RekordboxBaseline mixed = baselineOf(wm);
        write(mixed, {hot(1, 5000), hot(2, 20000)}, {});
        World nudgedMem = cuePair({hot(1, 5000), hot(2, 12000), mem(60100)}, {hot(1, 5000), hot(2, 20000)});
        const auto n = plan(nudgedMem, mixed);
        expect(n.conflicts.size() == 1
                   && n.conflicts[0].engineSide
                          == "Keep these 2 cues in Engine DJ, write 1 of them onto rekordbox and remove the memory cue "
                             "at 1:00.100 from rekordbox",
               "pad asked and memory cue near a removed one: Engine's button, got \""
                   + (n.conflicts.empty() ? std::string() : n.conflicts[0].engineSide) + "\"");
    }
    assert(failed == 0);
    std::cout << "cues Seabass replaced, review round 3 (#560) OK\n";
}

// #586: Analyse Again or Restore Analysis moves every cue of a track, also
// one rekordbox changed since the record and nobody decided about: that one
// is still offered.
void testMovedCuesStayUndecided()
{
    const std::string A = "music/a.mp3";
    double by = 40.0;  // every cue, with the grid
    const auto movedBy = [&by](std::vector<CuePoint> cues) {
        for (CuePoint &cue : cues) {
            cue.positionMs += by;
        }
        return cues;
    };
    // `rekordbox` exported over `both`, then the cues moved in each library.
    const auto after = [&](const std::vector<CuePoint> &both, const std::vector<CuePoint> &rekordbox,
                           RekordboxBaseline &record) {
        SeabassWrite move;
        move.pathKey = A;
        move.cuesBefore = rekordbox;
        move.cues = movedBy(rekordbox);
        move.cuesMoved = true;
        for (const CuePoint &cue : both) {
            move.engineMoved.emplace_back(cue, movedBy({cue}).front());
        }
        assert(recordSeabassWrites(record, {move}, {}).empty());
        std::vector<CuePoint> stored = movedBy(rekordbox);
        for (CuePoint &cue : stored) {
            cue.positionMs = std::trunc(cue.positionMs);  // rekordbox's files hold whole milliseconds
        }
        return plan(cuePair(stored, movedBy(both)), record);
    };
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL #586: " << what << "\n";
            ++failed;
        }
    };
    const auto offered = [](const EngineUpdateProposal &p) {
        return p.cuesToEngine.size() == 1 && p.cuesToRekordbox.empty() && p.conflicts.empty();
    };
    const std::vector<CuePoint> both{hot(1, 5000), hot(2, 10000), hot(3, 30000)};
    {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        expect(offered(after(both, {hot(1, 5000), hot(2, 12000), hot(3, 30000)}, record)), "a pad moved in rekordbox");
    }
    {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        expect(offered(after(both, {hot(1, 5000), hot(2, 10000), hot(3, 30000), hot(4, 50000)}, record)),
               "a pad set in rekordbox");
    }
    {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        expect(offered(after(both, {hot(1, 5000), hot(3, 30000)}, record)), "a pad cleared in rekordbox");
    }
    {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        const auto p = after(both, both, record);
        expect(p.cuesToEngine.empty() && p.cuesToRekordbox.empty() && p.conflicts.empty(), "nothing changed: nothing offered");
    }
    // Seabass had moved pad 2, and the export brought rekordbox's back.
    {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        const std::vector<CuePoint> edited{hot(1, 5000), hot(2, 20000), hot(3, 30000)};
        SeabassWrite edit;
        edit.pathKey = A;
        edit.cuesBefore = both;
        edit.cues = edited;
        assert(recordSeabassWrites(record, {edit}, {}).empty());
        const auto p = after(edited, both, record);
        expect(p.cuesToEngine.empty() && p.conflicts.empty() && p.cuesToRekordbox.size() == 1
                   && p.cuesToRekordbox[0].header.reason == EngineUpdateReason::ExportBroughtBack,
               "a pad the export brought back");
    }
    // Left out before the move: still left out after it, wherever the cue is.
    const auto staysLeftOut = [&](const std::vector<CuePoint> &engine, const std::vector<CuePoint> &recorded,
                                  const std::vector<CuePoint> &rekordbox, const std::string &what) {
        RekordboxBaseline record = baselineOf(cuePair(recorded, engine));
        setOrigin(record, ValueOrigin::Rekordbox);
        const auto before = plan(cuePair(rekordbox, engine), record);
        const auto leaveOut = [&record](const auto &rows) {
            for (const auto &row : rows) {
                for (const auto &item : row.header.cueItems) {
                    record.declined[item.key] = item.rekordboxState;
                }
            }
        };
        leaveOut(before.cuesToEngine);
        leaveOut(before.cuesToRekordbox);
        leaveOut(before.conflicts);
        expect(record.declined.size() == 1, what + ": offered before the move");
        const auto p = after(engine, rekordbox, record);
        expect(p.cuesToEngine.empty() && p.cuesToRekordbox.empty() && p.conflicts.empty(),
               what + ", left out: not offered after the move");
        expect(p.declinedSuppressed.size() == 1, what + ", left out: still counted as left out");
        // Beside it the record has where the pads moved with the grid were
        // (#560), which is no answer.
        const auto answers = std::count_if(record.declined.begin(), record.declined.end(),
                                           [](const auto &entry) { return parseItemKey(entry.first).has_value(); });
        expect(answers == 1, what + ", left out: one answer, not two");
    };
    CuePoint memory;
    memory.kind = CuePoint::Kind::Memory;
    memory.positionMs = 70000;
    for (const double amount : {40.0, 40.6, -300.0}) {
        by = amount;
        const std::string with = " (moved by " + std::to_string(amount) + ")";
        staysLeftOut(both, both, {hot(1, 5000), hot(2, 12000), hot(3, 30000)}, "a pad moved in rekordbox" + with);
        staysLeftOut(both, both, {hot(1, 5000), hot(2, 10000), hot(3, 30000), hot(4, 50000)},
                     "a pad set in rekordbox" + with);
        staysLeftOut(both, both, {hot(1, 5000), hot(3, 30000)}, "a pad cleared in rekordbox" + with);
        staysLeftOut(both, both, {hot(1, 5000), hot(2, 10000), hot(3, 30000), memory},
                     "a memory cue set in rekordbox" + with);
        // Engine has the memory cue on its first free pad.
        staysLeftOut({hot(1, 5000), hot(2, 10000), hot(3, 30000), hot(4, 70000)},
                     {hot(1, 5000), hot(2, 10000), hot(3, 30000), memory},
                     both, "a memory cue removed in rekordbox" + with);
    }
    // Engine has the pad elsewhere, or no longer: the recorded cue goes with
    // rekordbox's own, so the two are still told apart. Half a beat is 250 ms.
    by = -200.0;
    for (const std::vector<CuePoint> &engine :
         {std::vector<CuePoint>{hot(1, 5000), hot(2, 20000), hot(3, 30000)},
          std::vector<CuePoint>{hot(1, 5000), hot(3, 30000)}}) {
        RekordboxBaseline record = baselineOf(cuePair(both, both));
        setOrigin(record, ValueOrigin::Rekordbox);
        const auto p = after(engine, {hot(1, 5000), hot(2, 10350), hot(3, 30000)}, record);
        expect(p.conflicts.size() == 1 && p.cuesToEngine.empty(),
               "a pad changed in both: asked, also after a move the other way");
    }
    assert(failed == 0);
    std::cout << "a cue rekordbox changed is still offered after its track's grid moved (#586) OK\n";
}

// A file moved on the stick, then an export from a collection that still
// has the old path: rekordbox lists a file the stick lacks, and Engine's
// row at the new path pairs with nothing. Without both a title and an
// artist nothing names it as that track (titleArtistKey), so its removal
// is offered, not ticked, and the row says why. Such a track while no
// listed file is missing, or while each missing one pairs with an Engine
// row, is removed as before; so is a tagged one.
void testUntaggedMovedTrackRemoval()
{
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL untagged moved track: " << what << "\n";
            ++failed;
        }
    };
    const auto rows = [](const EngineUpdateProposal &p) {
        std::string text;
        for (const auto &r : p.tracksToRemove) {
            text += " [remove " + r.pathKey + (r.header.checkedByDefault ? ", ticked: " : ": ") + r.header.reasonText
                + "]";
        }
        for (const auto &c : p.conflicts) {
            text += " [asked: " + c.header.reasonText + "]";
        }
        return text.empty() ? std::string(" nothing") : text;
    };
    // The record: rekordbox's row at the new path, as the relink left it.
    World recorded;
    recorded.rekordbox = {rb("1", "Music/Moved.mp3"), rb("2", "Music/Other.mp3")};
    const RekordboxBaseline base = baselineOf(recorded);
    const auto world = [](const std::string &title, const std::string &artist, bool oldPathListed) {
        World w;
        w.rekordbox = {rb("2", "Music/Other.mp3")};
        if (oldPathListed) {
            w.rekordbox.push_back(rb("1", "Music/Old.mp3"));
            w.missingFiles = {"Music/Old.mp3"};
        }
        w.engine = {en("e1", "Music/Moved.mp3"), en("e2", "Music/Other.mp3")};
        w.engine[0].title = title;
        w.engine[0].artist = artist;
        w.importKey = {{"e1", 14204}, {"e2", 14204}};
        return w;
    };
    const std::string moved = "music/moved.mp3";
    const auto removal = [&](const EngineUpdateProposal &p) -> const TrackToRemove * {
        for (const auto &r : p.tracksToRemove) {
            if (r.pathKey == moved) {
                return &r;
            }
        }
        return nullptr;
    };
    for (const auto &[title, artist, what] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"", "", "no title, no artist"}, {"", "Artist", "no title, an artist"}, {"Title", "", "a title, no artist"}}) {
        const auto p = plan(world(title, artist, true), base);
        const TrackToRemove *r = removal(p);
        expect(r && !r->header.checkedByDefault, what + ", a listed file missing: offered unticked, got" + rows(p));
        expect(r && r->header.reasonText.find("it has no title or no artist") != std::string::npos,
               what + ": the row says why, got" + rows(p));
    }
    const auto ticked = [&](const EngineUpdateProposal &p, const std::string &what) {
        const TrackToRemove *r = removal(p);
        expect(r && r->header.checkedByDefault && r->header.reasonText.find("no title") == std::string::npos,
               what + ": removed as before, ticked, got" + rows(p));
    };
    ticked(plan(world("", "", false), base), "no title, no artist, no file missing");
    ticked(plan(world("Title", "Artist", true), base), "tagged, a listed file missing");
    // Minor 9: the one missing file pairs with an Engine row: it is not
    // the moved track, and the removal stays ticked.
    {
        World w = world("", "", false);
        w.missingFiles = {"Music/Other.mp3"};
        ticked(plan(w, base), "no title, no artist, the missing file pairs with Engine's row");
    }
    // SHOULD 8: whether a listed file is missing is worked out once per
    // plan, not once per such removal.
    {
        World many;
        World recordedMany;
        for (int i = 0; i < 20; ++i) {
            const std::string name = "Music/Gone" + std::to_string(i) + ".mp3";
            recordedMany.rekordbox.push_back(rb(std::to_string(100 + i), name));
            many.engine.push_back(en("e" + std::to_string(100 + i), name));
            many.engine.back().title.clear();
            many.engine.back().artist.clear();
            many.importKey["e" + std::to_string(100 + i)] = 14204;
        }
        for (int i = 0; i < 20; ++i) {
            const std::string name = "Music/Kept" + std::to_string(i) + ".mp3";
            recordedMany.rekordbox.push_back(rb(std::to_string(200 + i), name));
            many.rekordbox.push_back(rb(std::to_string(200 + i), name));
            many.engine.push_back(en("e" + std::to_string(200 + i), name));
            many.importKey["e" + std::to_string(200 + i)] = 14204;
        }
        EngineUpdateInput in;
        in.rekordbox = many.rekordbox;
        in.engine = many.engine;
        in.baseline = baselineOf(recordedMany);
        in.currentSequence = 15132;
        in.enginePdbImportKey = many.importKey;
        in.stickRelativeOf = stickRelative;
        in.pathKeyOf = lowerKey;
        auto looks = std::make_shared<int>(0);
        in.fileExists = [looks](const std::string &) {
            ++*looks;
            return true;
        };
        const auto p = EngineUpdatePlanner::plan(in);
        expect(p.tracksToRemove.size() == 20, "20 untagged removals planned, got " + std::to_string(p.tracksToRemove.size()));
        expect(*looks <= 20, "listed files looked at once per plan: " + std::to_string(*looks) + " looks for 20 tracks");
    }
    assert(failed == 0);
    std::cout << "untagged moved track: its removal is not ticked OK\n";
}

// A stick without a record, and a save of one ticked row with the rest left
// as the page listed it, nothing answered and nothing unticked: the rest is
// offered again, a question as a question (#570). Also after another save.
void testLeftOpenWithoutARecord()
{
    int failed = 0;
    const std::string Same = "Music/Same.mp3";
    const std::string Also = "Music/Also.mp3";
    const std::string Third = "Music/Third.mp3";
    // Same in both, New only in rekordbox: New is the one ticked.
    const auto world = [&] {
        World w;
        w.rekordbox = {rb("1", Same), rb("9", "Music/New.mp3")};
        w.engine = {en("e1", Same)};
        w.rekordbox[0].bpm = 120.0;
        w.engine[0].bpm = 120.0;
        w.importKey = {{"e1", 14204}};
        return w;
    };
    // The three tracks in both, in a playlist of each library, in this order.
    const auto listed = [&](const std::string &rekordboxName, const std::vector<std::string> &inRekordbox,
                            const std::string &engineName, const std::vector<std::string> &inEngine) {
        World w = world();
        w.rekordbox.push_back(rb("2", Also));
        w.rekordbox.push_back(rb("3", Third));
        w.engine.push_back(en("e2", Also));
        w.engine.push_back(en("e3", Third));
        w.importKey["e2"] = 14204;
        w.importKey["e3"] = 14204;
        w.rekordboxPlaylists = {{rekordboxName, false, 1}};
        if (!engineName.empty()) {
            w.enginePlaylists = {{engineName, false, 1}};
        }
        const auto put = [](std::vector<Track> &tracks, const std::string &name, const std::vector<std::string> &files) {
            for (std::size_t i = 0; i < files.size(); ++i) {
                byKey(tracks, lowerKey(files[i]))->playlists = {{name, static_cast<int>(i)}};
            }
        };
        put(w.rekordbox, rekordboxName, inRekordbox);
        put(w.engine, engineName, inEngine);
        return w;
    };

    std::vector<std::pair<std::string, World>> cases;
    const auto add = [&](const std::string &what, World w) { cases.emplace_back(what, std::move(w)); };
    {
        World w = world();
        w.rekordbox.push_back(rb("2", Also));
        add("a new track", std::move(w));
    }
    {
        World w = world();
        w.engine.push_back(en("e2", Also));
        w.importKey["e2"] = 14204;
        add("a track Engine imported and rekordbox no longer lists", std::move(w));
    }
    {
        World w = world();
        w.rekordbox[0].rating = 3;
        add("a rating Engine lacks", w);
        w.engine[0].rating = 5;
        add("two ratings", std::move(w));
    }
    {
        World w = world();
        w.rekordbox[0].comment = "from rekordbox";
        add("a comment Engine lacks", w);
        w.engine[0].comment = "from Engine";
        add("two comments", std::move(w));
    }
    {
        World w = world();
        w.rekordbox[0].cues = {hot(1, 5000)};
        add("a hot cue Engine lacks", w);
        w.engine[0].cues = {hot(1, 40000)};
        add("two hot cues on one pad", w);
        CuePoint loop = hot(1, 60000);
        loop.isLoop = true;
        loop.loopEndMs = 62000;
        w.engine[0].cues = {hot(1, 5000), loop};
        add("a hot cue and a loop on one of Engine's pads", w);
        CuePoint start;
        start.kind = CuePoint::Kind::Memory;
        w.rekordbox[0].cues = {start};
        add("a hot cue and a loop on one of Engine's pads, a cue at 0:00 in rekordbox", std::move(w));
    }
    add("a new playlist", listed("P", {Same, Also}, "", {}));
    add("a track only rekordbox has in the playlist", listed("P", {Same, Also}, "P", {Same}));
    add("a track only Engine has in the playlist", listed("P", {Same}, "P", {Same, Also}));
    add("two orders", listed("P", {Third, Same, Also}, "P", {Same, Also, Third}));
    add("a playlist that may be renamed", listed("New name", {Same, Also, Third}, "Old name", {Same, Also, Third}));

    {
        World w = listed("P", {}, "", {});
        w.rekordboxPlaylists = {{"P", false, 1}, {"P", false, 2}};
        byKey(w.rekordbox, lowerKey(Same))->playlists = {{"P", 0, 1}};
        byKey(w.rekordbox, lowerKey(Also))->playlists = {{"P", 0, 2}};
        add("two playlists of one name", std::move(w));
    }

    const std::string newKey = trackItemKey("music/new.mp3");
    // One of the questions answered with Engine's side, which writes nothing:
    // Engine's own from then on, and its mark is gone. Not the playlists of
    // one name, which the planner asks from the libraries as they are.
    const auto keepsAnswer = [&](const std::string &what, const World &w, const RekordboxBaseline &record,
                                 const EngineUpdateProposal &p) {
        for (const auto &c : p.conflicts) {
            if (!c.engineChoice.empty() || !isLeftOpen(record, c.header.key)) {
                continue;
            }
            const std::set<std::string> answer{c.header.key};
            RekordboxBaseline next = nextBaseline(&record, w.rekordbox, w.rekordboxPlaylists, 15132, answer, answer, {},
                                                  stickRelative, lowerKey);
            settleItemOrigins(next, &record, answer, answer, nullptr);
            settleLeftOpen(next, &record, askedWithoutRecord(p), answer, {}, p.leftOpenSettled);
            const auto after = plan(w, next);
            const bool asked = std::any_of(after.conflicts.begin(), after.conflicts.end(),
                                           [&](const auto &q) { return q.header.key == c.header.key; });
            const bool kept = std::any_of(after.engineOwnKept.begin(), after.engineOwnKept.end(),
                                          [&](const auto &q) { return q.header.key == c.header.key; });
            if (asked || !kept || isLeftOpen(next, c.header.key)) {
                std::cerr << "FAIL left open without a record, " << what << ": " << c.header.key
                          << " answered with Engine's side is " << (asked ? "asked again" : kept ? "still marked" : "lost")
                          << "\n";
                ++failed;
            }
        }
    };
    // What the page asks or offers, by key: true for a question.
    const auto openRows = [&](const EngineUpdateProposal &p) {
        std::map<std::string, bool> open;
        std::set<std::string> kept;
        for (const auto &row : p.engineOwnKept) {
            kept.insert(row.header.key);
        }
        for (const auto &row : p.notAdded) {
            kept.insert(row.header.key);
        }
        eachRow(p, [&](const EngineUpdateItemHeader &h) {
            if (h.key != newKey && !kept.count(h.key)) {
                open[h.key] = open[h.key] || h.conflict;
            }
        });
        return open;
    };
    const auto text = [](const std::map<std::string, bool> &open) {
        std::string out;
        for (const auto &[key, asked] : open) {
            out += " [" + key + (asked ? ", asked]" : ", offered]");
        }
        return out.empty() ? std::string(" nothing") : out;
    };
    // Every row left out instead ("Leave Out"): none is listed any more, not
    // as Engine's own either, each is counted as left out, and all of them
    // are offered again from there.
    for (const auto &[what, w] : cases) {
        const EngineUpdateProposal p = plan(w, std::nullopt);
        std::set<std::string> offered;
        std::map<std::string, std::string> out;
        const auto before = openRows(p);
        for (const auto &c : p.conflicts) {
            offered.insert(c.heldWhileOpen.begin(), c.heldWhileOpen.end());
        }
        eachRow(p, [&](const EngineUpdateItemHeader &h) {
            offered.insert(h.key);
            for (const auto &item : h.cueItems) {
                offered.insert(item.key);
            }
            if (h.conflict || (!before.count(h.key) && h.key != newKey)) {
                return;
            }
            if (h.cueItems.empty()) {
                out[h.key] = h.rekordboxState;
            }
            for (const auto &item : h.cueItems) {
                out[item.key] = item.rekordboxState;
            }
        });
        RekordboxBaseline record =
            nextBaseline(nullptr, w.rekordbox, w.rekordboxPlaylists, 15132, offered, {}, out, stickRelative, lowerKey);
        settleItemOrigins(record, nullptr, {}, offered, nullptr);
        settleLeftOpen(record, nullptr, askedWithoutRecord(p), {}, out, p.leftOpenSettled);
        const auto next = plan(w, record);
        std::set<std::string> listed;
        eachRow(next, [&](const EngineUpdateItemHeader &h) { listed.insert(h.key); });
        const std::set<std::string> counted(next.keptOut.begin(), next.keptOut.end());
        for (const auto &[key, state] : out) {
            if (listed.count(key) || !counted.count(key)) {
                std::cerr << "FAIL left out without a record, " << what << ": " << key
                          << (listed.count(key) ? " is listed\n" : " is not counted\n");
                ++failed;
            }
        }
        const auto again = plan(w, offeringAgain(record, next.keptOut));
        if (openRows(again) != before) {
            std::cerr << "FAIL left out without a record, " << what << ", offered again: was" << text(before) << ", is"
                      << text(openRows(again)) << "\n";
            ++failed;
        }
    }
    for (auto &[what, w] : cases) {
        EngineUpdateProposal p = plan(w, std::nullopt);
        const auto before = openRows(p);
        const bool newOffered = std::any_of(p.tracksToAdd.begin(), p.tracksToAdd.end(),
                                            [&](const TrackToAdd &row) { return row.header.key == newKey; });
        if (before.empty() || !newOffered) {
            std::cerr << "FAIL left open without a record, " << what << ": the test's own stick lists" << text(before) << "\n";
            ++failed;
            continue;
        }
        std::optional<RekordboxBaseline> record;
        for (const std::string save : {"the save", "another save"}) {
            std::set<std::string> offered(p.declinedSuppressed.begin(), p.declinedSuppressed.end());
            for (const auto &c : p.conflicts) {
                offered.insert(c.heldWhileOpen.begin(), c.heldWhileOpen.end());
            }
            eachRow(p, [&](const EngineUpdateItemHeader &h) {
                offered.insert(h.key);
                for (const auto &item : h.cueItems) {
                    offered.insert(item.key);
                }
            });
            std::set<std::string> applied;
            if (!record) {
                applied.insert(newKey);
                w.engine.push_back(en("e9", "Music/New.mp3"));
                w.importKey["e9"] = 0;
            }
            const RekordboxBaseline *previous = record ? &*record : nullptr;
            RekordboxBaseline next = nextBaseline(previous, w.rekordbox, w.rekordboxPlaylists, 15132, offered, applied, {},
                                                  stickRelative, lowerKey);
            settleItemOrigins(next, previous, applied, offered, nullptr);
            settleLeftOpen(next, previous, askedWithoutRecord(p), applied, {}, p.leftOpenSettled);
            record = std::move(next);
            p = plan(w, record);
            keepsAnswer(what, w, *record, p);
            for (const auto &c : p.conflicts) {
                if (isLeftOpen(*record, c.header.key)
                    && c.header.reasonText.find("Seabass last recorded") != std::string::npos) {
                    std::cerr << "FAIL left open without a record, " << what << ": says \"" << c.header.reasonText << "\"\n";
                    ++failed;
                }
            }
            // The DJ may have put Engine's in order since: never ticked.
            for (const auto &edit : p.membership) {
                if (edit.header.checkedByDefault && edit.header.key == orderItemKey(1)
                    && isLeftOpen(*record, edit.header.key)) {
                    std::cerr << "FAIL left open without a record, " << what << ": the order comes back ticked\n";
                    ++failed;
                }
            }
            const auto after = openRows(p);
            if (after != before) {
                std::cerr << "FAIL left open without a record, " << what << ", after " << save << ": was" << text(before)
                          << ", is" << text(after) << "\n";
                ++failed;
            }
        }
    }
    // A track put into one of two playlists of one name while that question
    // is open: with their names apart again it is offered, not taken for one
    // Engine took out.
    {
        World w = listed("P", {}, "", {});
        w.rekordboxPlaylists = {{"P", false, 1}, {"Q", false, 2}};
        w.enginePlaylists = {{"P", false, 1}, {"Q", false, 1}};
        byKey(w.rekordbox, lowerKey(Same))->playlists = {{"P", 0, 1}};
        byKey(w.rekordbox, lowerKey(Third))->playlists = {{"Q", 0, 2}};
        byKey(w.engine, lowerKey(Same))->playlists = {{"P", 0}};
        byKey(w.engine, lowerKey(Third))->playlists = {{"Q", 0}};
        const RekordboxBaseline base = baselineOf(w);
        World shared = w;
        shared.rekordboxPlaylists = {{"P", false, 1}, {"P", false, 2}};
        byKey(shared.rekordbox, lowerKey(Third))->playlists = {{"P", 0, 2}};
        byKey(shared.rekordbox, lowerKey(Also))->playlists = {{"P", 1, 2}};
        const auto asked = plan(shared, base);
        assert(asked.conflicts.size() == 1
               && asked.conflicts[0].header.reason == EngineUpdateReason::RekordboxPathShared
               && asked.conflicts[0].header.key == playlistItemKey(2));
        const auto record = recordAfterSave(base, shared, asked);
        World apart = w;
        byKey(apart.rekordbox, lowerKey(Also))->playlists = {{"Q", 1, 2}};
        const auto p = plan(apart, record);
        const bool offered = std::any_of(p.membership.begin(), p.membership.end(), [&](const MembershipEdit &edit) {
            return edit.kind == MembershipEdit::Kind::Add && edit.header.key == memberItemKey(2, lowerKey(Also));
        });
        if (!offered) {
            std::cerr << "FAIL two playlists of one name: the track put in while the question was open is not offered\n";
            ++failed;
        }
    }
    // Left open, and then the same in both libraries: the mark goes, and the
    // next difference is told as any other.
    {
        World w = listed("P", {Same}, "P", {Same, Also});
        RekordboxBaseline record = baselineOf(w);
        const std::string member = memberItemKey(1, lowerKey(Also));
        markLeftOpen(record, member);
        assert(plan(w, record).leftOpenSettled.empty());
        byKey(w.engine, lowerKey(Also))->playlists.clear();
        const auto agreed = plan(w, record);
        assert(agreed.leftOpenSettled == std::vector<std::string>{member});
        RekordboxBaseline next = nextBaseline(&record, w.rekordbox, w.rekordboxPlaylists, 15132, {}, {}, {},
                                              stickRelative, lowerKey);
        settleLeftOpen(next, &record, askedWithoutRecord(agreed), {}, {}, agreed.leftOpenSettled);
        assert(!isLeftOpen(next, member));
    }
    assert(failed == 0);
    std::cout << "a stick without a record: what a save leaves open is offered again (#570) OK\n";
}

void testSeabassAdditions()
{
    const std::string unknownTrack =
        "rekordbox no longer has this track. Seabass can't tell whether it was removed in rekordbox or added in "
        "Seabass.";
    const std::string unknownPlaylist =
        "rekordbox no longer has this playlist. Seabass can't tell whether it was removed in rekordbox or made in "
        "Seabass.";
    const std::string unknownEntry = "rekordbox no longer has this track in \"P\". Seabass can't tell whether it was "
                                     "taken out in rekordbox or put there in Seabass.";
    // A record of a build before #559 (a test build since #457: in step,
    // no marks): nothing in it is known to be rekordbox's.
    {
        const AdditionsStick s = additionsStick();
        const RekordboxBaseline old = baselineFrom(s.recorded.rekordbox,
                                                   seabass::testing::titled(s.recorded.rekordboxPlaylists), 14204,
                                                   stickRelative, lowerKey);
        const auto p = plan(s.now, old);
        expectAdditions(p.tracksToRemove.empty() && p.playlistsToDelete.empty() && p.membership.empty(),
                        "a record without marks ticks no removal");
        expectAsked(p, "track:music/c.mp3", unknownTrack, "record without marks");
        expectAsked(p, "playlist:2", unknownPlaylist, "record without marks");
        expectAsked(p, "member:1:music/a.mp3", unknownEntry, "record without marks");
    }
    // A record that marks Seabass's additions.
    {
        const AdditionsStick s = additionsStick();
        RekordboxBaseline marked = baselineOf(s.recorded);
        setItemOrigin(marked, "track:music/c.mp3", ItemOrigin::Seabass);
        setItemOrigin(marked, "playlist:2", ItemOrigin::Seabass);
        setItemOrigin(marked, "member:2:music/a.mp3", ItemOrigin::Seabass);
        setItemOrigin(marked, "member:1:music/a.mp3", ItemOrigin::Seabass);
        const auto p = plan(s.now, marked);
        expectAdditions(p.tracksToRemove.empty() && p.playlistsToDelete.empty() && p.membership.empty(),
                        "a marked addition is no ticked removal");
        expectAsked(p, "track:music/c.mp3", "Seabass added this track; rekordbox doesn't have it.", "marked");
        expectAsked(p, "playlist:2", "Seabass added this playlist; rekordbox doesn't have it.", "marked");
        expectAsked(p, "member:1:music/a.mp3", "Seabass added this track to \"P\"; rekordbox doesn't have it there.",
                    "marked");
    }
    // Unmarked in a record that marks: rekordbox's, ticked as before.
    {
        const AdditionsStick s = additionsStick();
        const auto p = plan(s.now, baselineOf(s.recorded));
        expectAdditions(p.tracksToRemove.size() == 1 && p.tracksToRemove[0].header.checkedByDefault,
                        "rekordbox's track removed: ticked");
        expectAdditions(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].header.checkedByDefault,
                        "rekordbox's playlist deleted: ticked");
        expectAdditions(p.membership.size() == 1 && p.membership[0].header.checkedByDefault,
                        "rekordbox's entry taken out: ticked");
        expectAdditions(p.conflicts.empty(), "rekordbox's removals ask nothing");
    }
    // The entries nothing says the maker of: one question a playlist, with
    // how many and the first few, whose answer goes for all of them.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}}), rb("4", "Music/D.mp3", {{"P", 3}}),
                       rb("5", "Music/E.mp3", {{"P", 4}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}}), en("e4", "Music/D.mp3", {{"P", 3}}),
                    en("e5", "Music/E.mp3", {{"P", 4}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        RekordboxBaseline base = baselineOf(w);
        for (const char *key : {"music/a.mp3", "music/b.mp3", "music/c.mp3", "music/d.mp3"}) {
            setItemOrigin(base, memberItemKey(1, key), ItemOrigin::Unknown);
        }
        for (auto &t : w.rekordbox) {
            if (keyOf(t) != "music/e.mp3") {
                t.playlists.clear();
            }
        }
        w.rekordbox[4].playlists = {{"P", 0}};
        const auto p = plan(w, base);
        expectAdditions(p.membership.empty(), "unknown entries are no ticked removal");
        expectAdditions(p.conflicts.size() == 1, "one question for the playlist's unknown entries");
        if (p.conflicts.size() == 1) {
            const auto &c = p.conflicts[0];
            expectAdditions(c.rekordboxChoice.size() == 4, "the answer takes out all four");
            expectAdditions(c.heldWhileOpen.size() == 3, "the other three are held while it is open");
            expectAdditions(c.header.reasonText
                                == "rekordbox no longer has these 4 tracks in \"P\": \"Music/A.mp3\", \"Music/B.mp3\", "
                                   "\"Music/C.mp3\" and 1 more. Seabass can't tell whether they were taken out in "
                                   "rekordbox or put there in Seabass.",
                            "the grouped question names the count and the first few: " + c.header.reasonText);
            expectAdditions(c.rekordboxSide == "Take these 4 tracks out of \"P\" in Engine DJ"
                                && c.engineSide == "Keep them in \"P\"",
                            "the grouped answers: " + c.rekordboxSide + " / " + c.engineSide);
        }
    }
    assert(seabassAdditionsFailures == 0);
    std::cout << "#559: Seabass's additions and unknown items are asked, rekordbox's ticked OK\n";
}

// #559, review of 28 Dec: four ways a removal of Seabass's own work was
// still ticked.
void testSeabassAdditionsReview()
{
    seabassAdditionsFailures = 0;
    // MUST 1: Seabass's playlist "Old" (5), whose id rekordbox gave to
    // another (#99): its delete has the plan's key reused:5:Old, and is
    // Seabass's all the same.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}}), rb("2", "Music/B.mp3", {{"Old", 1}}),
                       rb("3", "Music/C.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}}), en("e2", "Music/B.mp3", {{"Old", 1}}),
                    en("e3", "Music/C.mp3")};
        w.rekordboxPlaylists = {{"Old", false, 5}};
        w.enginePlaylists = {{"Old", false, 1}};
        RekordboxBaseline base = baselineOf(w);
        setItemOrigin(base, "playlist:5", ItemOrigin::Seabass);
        w.rekordbox[0].playlists.clear();
        w.rekordbox[1].playlists.clear();
        w.rekordbox[2].playlists = {{"NewF/Kid", 0}};
        w.rekordboxPlaylists = {{"NewF", true, 5}, {"NewF/Kid", false, 6}};
        const auto p = plan(w, base);
        expectAdditions(p.playlistsToDelete.empty(), "MUST 1: Seabass's playlist under a reused id: no ticked delete");
        expectAsked(p, "reused:5:Old", "Seabass added this playlist; rekordbox doesn't have it.", "MUST 1");
    }
    // MUST 2: rekordbox's playlist "P" (1) deleted in rekordbox, holding
    // entries Seabass added (or nothing says who did): the delete takes them
    // along, so it is asked, with how many.
    for (const ItemOrigin origin : {ItemOrigin::Seabass, ItemOrigin::Unknown}) {
        const std::string what = origin == ItemOrigin::Seabass ? "MUST 2, Seabass's entries" : "MUST 2, unknown entries";
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 1}}), rb("2", "Music/B.mp3", {{"P", 1, 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2, 1}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        RekordboxBaseline base = baselineOf(w);
        setItemOrigin(base, memberItemKey(1, "music/b.mp3"), origin);
        setItemOrigin(base, memberItemKey(1, "music/c.mp3"), origin);
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        w.rekordboxPlaylists.clear();
        const auto p = plan(w, base);
        expectAdditions(p.playlistsToDelete.empty(), what + ": no ticked delete");
        expectAsked(p, "playlist:1",
                    origin == ItemOrigin::Seabass
                        ? "rekordbox no longer has this playlist, and Seabass added 2 of the tracks in it."
                        : "rekordbox no longer has this playlist, and Seabass can't tell whether 2 of the tracks in it "
                          "were put there in rekordbox or in Seabass.",
                    what);
        // Answered, and the save stopped before the delete: the same question.
        const std::set<std::string> answered{"playlist:1"};
        RekordboxBaseline stopped = nextBaseline(&base, w.rekordbox, w.rekordboxPlaylists, 15132, answered, answered, {},
                                                 stickRelative, lowerKey);
        settleItemOrigins(stopped, &base, answered, answered, nullptr);
        keepPreviousItems(stopped, &base, answered);
        const auto again = plan(w, stopped);
        expectAdditions(again.playlistsToDelete.empty(), what + ", the save stopped: no plain delete");
        expectAsked(again, "playlist:1", p.conflicts.empty() ? "" : p.conflicts[0].header.reasonText,
                    what + ", the save stopped");
    }
    // MUST 2 under a reused id: the old playlist's entry was Seabass's.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}}), rb("2", "Music/B.mp3", {{"Old", 1}}),
                       rb("3", "Music/C.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}}), en("e2", "Music/B.mp3", {{"Old", 1}}),
                    en("e3", "Music/C.mp3")};
        w.rekordboxPlaylists = {{"Old", false, 5}};
        w.enginePlaylists = {{"Old", false, 1}};
        RekordboxBaseline base = baselineOf(w);
        setItemOrigin(base, memberItemKey(5, "music/b.mp3"), ItemOrigin::Seabass);
        w.rekordbox[0].playlists.clear();
        w.rekordbox[1].playlists.clear();
        w.rekordbox[2].playlists = {{"NewF/Kid", 0}};
        w.rekordboxPlaylists = {{"NewF", true, 5}, {"NewF/Kid", false, 6}};
        const auto p = plan(w, base);
        expectAdditions(p.playlistsToDelete.empty(), "MUST 2, reused id: no ticked delete");
        expectAsked(p, "reused:5:Old", "rekordbox no longer has this playlist, and Seabass added 1 of the tracks in it.",
                    "MUST 2, reused id");
    }
    // MUST 4: C is in "P" on both sides but not in the record; rekordbox
    // renames P and Sync applies it. The rename brought nothing of P's
    // entries, so C stays of no known maker, and its removal is asked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 1}}), rb("3", "Music/C.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e3", "Music/C.mp3", {{"P", 1}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const RekordboxBaseline base = baselineOf(w);
        w.rekordbox[0].playlists = {{"Q", 0, 1}};
        w.rekordbox[1].playlists = {{"Q", 1, 1}};
        w.rekordboxPlaylists = {{"Q", false, 1}};
        const auto p = plan(w, base);
        expectAdditions(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].header.checkedByDefault,
                        "MUST 4: precondition: the rename is ticked");
        World after = w;
        apply(after, p);
        const RekordboxBaseline next = recordAfterSave(base, w, p);
        expectAdditions(itemOrigin(next, memberItemKey(1, "music/c.mp3")) != ItemOrigin::Rekordbox,
                        "MUST 4: a rename does not make C rekordbox's");
        after.rekordbox[1].playlists.clear();
        const auto q = plan(after, next);
        expectAdditions(q.membership.empty(), "MUST 4: C's removal is not ticked");
        expectAdditions(conflictAbout(q, memberItemKey(1, "music/c.mp3")) != nullptr, "MUST 4: C's removal is asked");
    }
    // Round 2 (FMI's decision): a track rekordbox removed that is in a
    // playlist Seabass made, or that Seabass put into one, stays on offer
    // unticked, and the row names the playlist. Not for unknown ones.
    for (const std::string how : {"playlist", "entry", "unknown entry", "rekordbox's"}) {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 1}, {"Mine", 0, 2}}), rb("2", "Music/B.mp3", {{"P", 1, 1}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}, {"Mine", 0}}), en("e2", "Music/B.mp3", {{"P", 1}})};
        w.rekordboxPlaylists = {{"P", false, 1}, {"Mine", false, 2}};
        w.enginePlaylists = {{"P", false, 1}, {"Mine", false, 1}};
        RekordboxBaseline base = baselineOf(w);
        if (how == "playlist") {
            setItemOrigin(base, "playlist:2", ItemOrigin::Seabass);
        } else if (how == "entry") {
            setItemOrigin(base, memberItemKey(1, "music/a.mp3"), ItemOrigin::Seabass);
        } else if (how == "unknown entry") {
            setItemOrigin(base, memberItemKey(1, "music/a.mp3"), ItemOrigin::Unknown);
        }
        w.rekordbox.erase(w.rekordbox.begin());
        const auto p = plan(w, base);
        const TrackToRemove *removal = nullptr;
        for (const auto &remove : p.tracksToRemove) {
            if (remove.header.key == "track:music/a.mp3") {
                removal = &remove;
            }
        }
        const std::string what = "Round 2, removed track, " + how;
        expectAdditions(removal != nullptr, what + ": the removal is on offer");
        if (!removal) {
            continue;
        }
        const bool seabass = how == "playlist" || how == "entry";
        const std::string also = std::string("; also in your playlist \"") + (how == "playlist" ? "Mine" : "P")
            + "\", so it is not ticked";
        expectAdditions(removal->header.checkedByDefault != seabass,
                        what + (seabass ? ": not ticked" : ": ticked as before"));
        expectAdditions((removal->header.reasonText.find(also) != std::string::npos) == seabass,
                        what + ": the row " + (seabass ? "names" : "does not name") + " the playlist, got \""
                            + removal->header.reasonText + "\"");
    }
    assert(seabassAdditionsFailures == 0);
    std::cout << "#559 review: reused id, a deleted playlist's entries, a rename: asked OK\n";
}

int main()
{
    // #516 (round 2 review, M3): a loop of Engine's that Sync put onto
    // another pad in rekordbox, beside Engine's hot cue on its own pad.
    // With a record of the track, from after that Sync or from before it,
    // the page plans what Sync Cue Points plans: nothing. Never the loop
    // back onto rekordbox's pad 1 beside the hot cue, never twice.
    {
        int failed = 0;
        const auto expectNothing = [&failed](const EngineUpdateProposal &p, const std::string &what) {
            if (!p.cuesToRekordbox.empty() || !p.cuesToEngine.empty() || !p.conflicts.empty()) {
                ++failed;
                std::cerr << "FAILED moved loop, " << what << ": nothing planned (" << p.cuesToRekordbox.size()
                          << " onto rekordbox, " << p.cuesToEngine.size() << " onto Engine, " << p.conflicts.size()
                          << " conflicts)\n";
            }
        };
        World w = cuePair({hot(1, 10000), hotLoop(3, 30251, 32251)}, {hot(1, 10000), hotLoop(1, 30251, 32251)});
        expectNothing(plan(w, baselineOf(w)), "record from after the Sync");
        World before = cuePair({hot(1, 10000)}, {hot(1, 10000), hotLoop(1, 30251, 32251)});
        expectNothing(plan(w, baselineOf(before)), "record from before the Sync");
        // Nothing to do: not even a row that holds it out.
        if (!plan(w, baselineOf(w)).engineOwnKept.empty()) {
            ++failed;
            std::cerr << "FAILED moved loop: nothing to do is quiet, no row\n";
        }
        assert(failed == 0);
        std::cout << "a loop Sync moved to another pad stays there OK\n";
    }
    // #516 (round 3, M1): such a track is planned by Sync Cue Points' rules,
    // which know no record, so a deletion made in rekordbox would read as a
    // cue only Engine has and go back. The page writes nothing for such a
    // track: it holds its cues out and names Sync Cue Points. Here hot cue 5
    // and a memory cue (Engine's pad 2) were rekordbox's own, and the DJ
    // deleted both in rekordbox.
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                ++failed;
                std::cerr << "FAILED deleted in rekordbox beside a moved loop: " << what << "\n";
            }
        };
        const World recorded = cuePair({hot(1, 10000), hotLoop(3, 30251, 32251), hot(5, 60000), mem(80000)},
                                       {hot(1, 10000), hotLoop(1, 30251, 32251), hot(2, 80000), hot(5, 60000)});
        RekordboxBaseline base = baselineOf(recorded);
        setOrigin(base, ValueOrigin::Rekordbox);
        World w = recorded;
        w.rekordbox[0].cues = {hot(1, 10000), hotLoop(3, 30251, 32251)};
        const auto p = plan(w, base);
        for (const auto &edit : p.cuesToRekordbox) {
            for (const CuePoint &cue : edit.plan.cuesToApply) {
                expect(!(cue.kind == CuePoint::Kind::Hot && !cue.isLoop && cue.hotCueNumber == 5),
                       "hot cue 5 does not come back onto rekordbox");
                expect(!(cue.kind == CuePoint::Kind::Hot && !cue.isLoop && cue.positionMs == 80000),
                       "the memory cue does not come back as a hot cue");
            }
        }
        expect(p.cuesToRekordbox.empty() && p.cuesToEngine.empty() && p.conflicts.empty(),
               "no write and no question for the track (" + std::to_string(p.cuesToRekordbox.size()) + " onto rekordbox, "
                   + std::to_string(p.cuesToEngine.size()) + " onto Engine, " + std::to_string(p.conflicts.size())
                   + " conflicts)");
        const auto held = std::find_if(p.engineOwnKept.begin(), p.engineOwnKept.end(), [](const EngineOwnItem &kept) {
            return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
        });
        expect(held != p.engineOwnKept.end(), "one row holds the track's cues out");
        if (held != p.engineOwnKept.end()) {
            expect(held->header.reasonText.find("Sync Cue Points") != std::string::npos,
                   "its reason names Sync Cue Points: " + held->header.reasonText);
            // Round 4, S3: that page brings back a cue deleted in rekordbox.
            expect(held->header.reasonText.find("copies a cue you deleted in rekordbox back from Engine DJ; delete it "
                                                "in Engine DJ too if it should go")
                       != std::string::npos,
                   "its reason says Sync Cue Points copies a deleted cue back: " + held->header.reasonText);
            expect(!held->header.checkedByDefault, "never ticked");
            // The record keeps the track's cues as they were: the items of
            // the deleted pad and memory cue are among the row's.
            const auto covers = [&](const std::string &key) {
                return std::any_of(held->header.cueItems.begin(), held->header.cueItems.end(),
                                   [&](const CueItemState &item) { return item.key == key; });
            };
            expect(covers("cue:hot:5:music/a.mp3"), "the row covers pad 5");
            expect(covers(cueItemKey("music/a.mp3", mem(80000))), "the row covers the memory cue");
        }
        assert(failed == 0);
        std::cout << "a deletion in rekordbox beside a moved loop is not undone OK\n";
    }

    // #516 round 5: Engine holds the same loop on two pads. The page holds
    // the track out with Sync Cue Points' words, with or without a record,
    // beside a hot cue or not; nothing is written, nothing asked.
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                ++failed;
                std::cerr << "FAILED same loop on two pads: " << what << "\n";
            }
        };
        const std::vector<CuePoint> beside{hot(1, 10000), hotLoop(1, 120000, 122000), hot(2, 20000),
                                           hotLoop(4, 120000, 122000)};
        const std::vector<CuePoint> alone{hot(2, 20000), hotLoop(1, 120000, 122000), hotLoop(4, 120000, 122000)};
        for (const auto &[what, engineCues, withRecord] :
             std::vector<std::tuple<std::string, std::vector<CuePoint>, bool>>{{"beside a hot cue, no record", beside, false},
                                                                              {"beside a hot cue, a record", beside, true},
                                                                              {"alone, no record", alone, false},
                                                                              {"alone, a record", alone, true}}) {
            const World recorded = cuePair({hot(1, 10000), hot(2, 20000), hotLoop(3, 120000, 122000)}, engineCues);
            World w = recorded;
            w.rekordbox[0].cues.push_back(mem(180000));  // new in rekordbox
            const auto p = withRecord ? plan(w, baselineOf(recorded)) : plan(w, std::nullopt);
            expect(p.cuesToRekordbox.empty() && p.cuesToEngine.empty() && p.conflicts.empty(),
                   what + ": no write and no question (" + std::to_string(p.cuesToRekordbox.size()) + " onto rekordbox, "
                       + std::to_string(p.cuesToEngine.size()) + " onto Engine, " + std::to_string(p.conflicts.size())
                       + " conflicts)");
            const auto held = std::find_if(p.engineOwnKept.begin(), p.engineOwnKept.end(), [](const EngineOwnItem &kept) {
                return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
            });
            expect(held != p.engineOwnKept.end(), what + ": one row holds the track out");
            if (held != p.engineOwnKept.end()) {
                expect(held->header.reasonText.find("Engine DJ has the same loop on pads 1 and 4. Delete one of them "
                                                    "in Browse Library, then Sync again")
                           != std::string::npos,
                       what + ": the row names pads 1 and 4: " + held->header.reasonText);
                expect(!held->header.checkedByDefault, what + ": never ticked");
            }
        }
        assert(failed == 0);
        std::cout << "the same loop on two Engine pads is held out OK\n";
    }

    // #516 round 5 (review 4, S3): with no record, a track whose rekordbox
    // answer Sync Cue Points withholds (it would put the loop on Engine
    // twice) is held out here, and the row says what that answer would do,
    // how to have it, and that Sync Cue Points offers Engine DJ's.
    {
        World w = cuePair({hot(1, 400), hotLoop(2, 120000, 122000)}, {hotLoop(1, 120000, 122000)});
        const auto p = plan(w, std::nullopt);
        const auto held = std::find_if(p.engineOwnKept.begin(), p.engineOwnKept.end(), [](const EngineOwnItem &kept) {
            return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
        });
        const std::string says = "The cue points of this track differ and are not synced here: rekordbox's cues cannot "
                                 "be used, as Engine DJ would get the loop at 2:00.000 twice. To use them, delete or "
                                 "move that loop in Browse Library, then Sync again. Sync Cue Points offers Engine DJ's.";
        if (held == p.engineOwnKept.end() || held->header.reasonText != says) {
            std::cerr << "FAILED a withheld answer is said: \""
                      << (held == p.engineOwnKept.end() ? std::string("no row") : held->header.reasonText) << "\"\n";
            return 1;
        }
        std::cout << "a withheld answer is said on the page OK\n";
    }

    // #516 round 5 (review 4, M2): a track held out, then a save of the
    // page for something else, then the next visit. The save records the
    // track; the record's three-way merge must not write what Sync Cue
    // Points held out: its writes go through the same last check.
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                ++failed;
                std::cerr << "FAILED held out, saved, visited again: " << what << "\n";
            }
        };
        World w = cuePair({hotLoop(2, 120000, 122000)}, {hotLoop(1, 120000, 122000)});
        World none = w;
        none.rekordbox.clear();
        const RekordboxBaseline noRecord = baselineOf(none);
        const auto first = plan(w, noRecord);
        expect(first.cuesToEngine.empty() && first.cuesToRekordbox.empty() && first.conflicts.empty(),
               "the first visit writes nothing and asks nothing");
        const RekordboxBaseline saved = recordAfterSave(noRecord, w, first);
        const auto second = plan(w, saved);
        const auto loopOnBoth = [](const std::vector<CuePoint> &cues) {
            return std::count_if(cues.begin(), cues.end(), [](const CuePoint &c) {
                       return c.kind == CuePoint::Kind::Hot && c.isLoop && c.positionMs == 120000;
                   }) > 1;
        };
        for (const auto *rows : {&second.cuesToEngine, &second.cuesToRekordbox}) {
            for (const auto &edit : *rows) {
                expect(!loopOnBoth(edit.plan.cuesToApply), "no write puts the loop on two pads ("
                                                               + std::string(rows == &second.cuesToEngine ? "onto Engine"
                                                                                                          : "onto rekordbox")
                                                               + ": " + edit.header.reasonText + ")");
            }
        }
        expect(second.cuesToEngine.empty() && second.cuesToRekordbox.empty() && second.conflicts.empty(),
               "the second visit writes nothing either (" + std::to_string(second.cuesToRekordbox.size())
                   + " onto rekordbox, " + std::to_string(second.cuesToEngine.size()) + " onto Engine, "
                   + std::to_string(second.conflicts.size()) + " conflicts)");
        const bool held = std::any_of(second.engineOwnKept.begin(), second.engineOwnKept.end(), [](const EngineOwnItem &kept) {
            return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
        });
        expect(held, "the second visit holds the track out, said");
        // Round 5 (review 4, N1 and S3): said as what the write would do.
        for (const auto &[what, visit] : {std::pair<std::string, const EngineUpdateProposal *>{"first", &first},
                                          std::pair<std::string, const EngineUpdateProposal *>{"second", &second}}) {
            for (const EngineOwnItem &kept : visit->engineOwnKept) {
                if (kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut) {
                    expect(kept.header.reasonText.find("Engine DJ would get the loop at 2:00.000 twice. To use them, "
                                                       "delete or move that loop in Browse Library, then Sync again.")
                               != std::string::npos,
                           "the " + what + " visit says the loop would be on Engine twice: " + kept.header.reasonText);
                }
            }
        }
        assert(failed == 0);
        std::cout << "a held-out track stays held out after a save OK\n";
    }

    // #516 round 6 (review 5, M1): the record's merge writes only part of
    // the source on purpose (one row a direction, a conflict apart, what
    // Engine changed left alone, what the DJ declined left out), so an
    // ordinary track with a loop on an Engine pad and two unrelated
    // changes is not held out: its rows are the merge's own, as they were
    // before the merge's writes went through the last check (6d31353f3).
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                ++failed;
                std::cerr << "FAILED the merge's partial writes: " << what << "\n";
            }
        };
        const auto rows = [](const EngineUpdateProposal &p) {
            std::string text;
            const auto cues = [](const std::vector<CuePoint> &list) {
                std::string out;
                for (const CuePoint &c : list) {
                    out += std::string(out.empty() ? "" : ", ") + (c.kind == CuePoint::Kind::Hot ? "hot " : "mem ")
                        + (c.kind == CuePoint::Kind::Hot ? std::to_string(c.hotCueNumber) + " " : "")
                        + std::to_string(static_cast<long>(c.positionMs)) + (c.isLoop ? " loop" : "");
                }
                return out;
            };
            for (const auto &e : p.cuesToEngine) {
                text += "\n  onto Engine" + std::string(e.header.checkedByDefault ? " (ticked)" : "") + ": "
                    + e.header.reasonText + " [" + cues(e.plan.cuesToApply) + "]";
            }
            for (const auto &e : p.cuesToRekordbox) {
                text += "\n  onto rekordbox" + std::string(e.header.checkedByDefault ? " (ticked)" : "") + ": "
                    + e.header.reasonText + " [" + cues(e.plan.cuesToApply) + "]";
            }
            for (const auto &c : p.conflicts) {
                text += "\n  conflict: " + c.header.reasonText;
            }
            for (const auto &k : p.engineOwnKept) {
                text += "\n  kept: " + k.header.reasonText;
            }
            return text;
        };
        const auto heldOut = [](const EngineUpdateProposal &p) {
            return std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(), [](const EngineOwnItem &kept) {
                return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
            });
        };
        const auto has = [](const std::vector<CuePoint> &cues, const CuePoint &cue) {
            return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
                return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && c.positionMs == cue.positionMs
                    && c.isLoop == cue.isLoop;
            });
        };
        const auto keptPad = [](const EngineUpdateProposal &p, int pad) {
            const std::string key = "cue:hot:" + std::to_string(pad) + ":music/a.mp3";
            return std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(), [&](const EngineOwnItem &kept) {
                return kept.header.reason == EngineUpdateReason::EngineOwn
                    && (kept.header.key == key
                        || std::any_of(kept.header.cueItems.begin(), kept.header.cueItems.end(),
                                       [&](const CueItemState &item) { return item.key == key; }));
            });
        };

        // a. A cue moved on the player (pad 2), another in rekordbox (pad
        // 1): rekordbox's pad 1 goes onto Engine, ticked; Engine's pad 2
        // stays as Engine's own.
        {
            const World recorded = cuePair({hot(1, 10000), hot(2, 20000), hotLoop(3, 120000, 122000)},
                                           {hot(1, 10000), hot(2, 20000), hotLoop(3, 120000, 122000)});
            World w = recorded;
            w.rekordbox[0].cues = {hot(1, 15000), hot(2, 20000), hotLoop(3, 120000, 122000)};
            w.engine[0].cues = {hot(1, 10000), hot(2, 40000), hotLoop(3, 120000, 122000)};
            const auto p = plan(w, baselineOf(recorded));
            const std::string all = rows(p);
            expect(!heldOut(p), "a: not held out:" + all);
            expect(p.cuesToEngine.size() == 1 && p.cuesToRekordbox.empty() && p.conflicts.empty(),
                   "a: one row onto Engine, nothing else:" + all);
            if (p.cuesToEngine.size() == 1) {
                const CueEdit &edit = p.cuesToEngine.front();
                expect(edit.header.checkedByDefault, "a: the row is ticked:" + all);
                expect(has(edit.plan.cuesToApply, hot(1, 15000)) && has(edit.plan.cuesToApply, hot(2, 40000))
                           && has(edit.plan.cuesToApply, hotLoop(3, 120000, 122000))
                           && edit.plan.cuesToApply.size() == 3,
                       "a: Engine gets pad 1 at 0:15, keeps its pad 2 at 0:40 and the loop:" + all);
            }
            expect(keptPad(p, 2), "a: pad 2 is kept as Engine's own:" + all);
        }

        // b. A loop made on the player (pad 5), pad 1 moved in rekordbox:
        // one row each way, both ticked.
        {
            const World recorded = cuePair({hot(1, 10000)}, {hot(1, 10000)});
            World w = recorded;
            w.rekordbox[0].cues = {hot(1, 15000)};
            w.engine[0].cues = {hot(1, 10000), hotLoop(5, 120000, 122000)};
            const auto p = plan(w, baselineOf(recorded));
            const std::string all = rows(p);
            expect(!heldOut(p), "b: not held out:" + all);
            expect(p.cuesToEngine.size() == 1 && p.cuesToRekordbox.size() == 1 && p.conflicts.empty(),
                   "b: one row each way:" + all);
            if (p.cuesToEngine.size() == 1 && p.cuesToRekordbox.size() == 1) {
                const CueEdit &onto = p.cuesToEngine.front();
                const CueEdit &back = p.cuesToRekordbox.front();
                expect(onto.header.checkedByDefault && back.header.checkedByDefault, "b: both ticked:" + all);
                expect(has(onto.plan.cuesToApply, hot(1, 15000)) && has(onto.plan.cuesToApply, hotLoop(5, 120000, 122000)),
                       "b: Engine gets pad 1 at 0:15 and keeps its loop:" + all);
                expect(has(back.plan.cuesToApply, hot(1, 15000)) && has(back.plan.cuesToApply, hotLoop(5, 120000, 122000))
                           && !has(back.plan.cuesToApply, hot(1, 10000)),
                       "b: rekordbox gets the loop and keeps its pad 1 at 0:15:" + all);
            }
        }

        // c. A pad in conflict (pad 2 moved on both sides) beside an
        // ordinary row (pad 1 moved in rekordbox).
        {
            const World recorded = cuePair({hot(1, 10000), hot(2, 20000), hotLoop(3, 120000, 122000)},
                                           {hot(1, 10000), hot(2, 20000), hotLoop(3, 120000, 122000)});
            World w = recorded;
            w.rekordbox[0].cues = {hot(1, 15000), hot(2, 30000), hotLoop(3, 120000, 122000)};
            w.engine[0].cues = {hot(1, 10000), hot(2, 40000), hotLoop(3, 120000, 122000)};
            const auto p = plan(w, baselineOf(recorded));
            const std::string all = rows(p);
            expect(!heldOut(p), "c: not held out:" + all);
            expect(p.cuesToEngine.size() == 1 && p.cuesToRekordbox.empty() && p.conflicts.size() == 1,
                   "c: one row onto Engine and the conflict:" + all);
            if (p.cuesToEngine.size() == 1) {
                const CueEdit &edit = p.cuesToEngine.front();
                expect(edit.header.checkedByDefault, "c: the row is ticked:" + all);
                expect(has(edit.plan.cuesToApply, hot(1, 15000)) && has(edit.plan.cuesToApply, hot(2, 40000))
                           && has(edit.plan.cuesToApply, hotLoop(3, 120000, 122000)),
                       "c: Engine gets pad 1 and keeps pad 2 until the conflict is answered:" + all);
            }
        }

        // d. A row the DJ declined (pad 1 moved in rekordbox, unticked at
        // a save), then a hot cue made on the player: the new pad goes
        // back, the declined pad stays as it is on both sides.
        {
            const World recorded = cuePair({hot(1, 10000), hotLoop(3, 120000, 122000)},
                                           {hot(1, 10000), hotLoop(3, 120000, 122000)});
            const RekordboxBaseline base = baselineOf(recorded);
            World w = recorded;
            w.rekordbox[0].cues = {hot(1, 15000), hotLoop(3, 120000, 122000)};
            const auto first = plan(w, base);
            expect(first.cuesToEngine.size() == 1 && !heldOut(first), "d: the first visit offers pad 1:" + rows(first));
            std::set<std::string> unticked;
            for (const auto &e : first.cuesToEngine) {
                unticked.insert(e.header.key);
            }
            const RekordboxBaseline saved = recordAfterSave(base, w, first, unticked);
            w.engine[0].cues.push_back(hot(2, 20000));
            const auto p = plan(w, saved);
            const std::string all = rows(p);
            expect(!heldOut(p), "d: not held out:" + all);
            expect(p.cuesToEngine.empty() && p.cuesToRekordbox.size() == 1 && p.conflicts.empty(),
                   "d: one row onto rekordbox, nothing else:" + all);
            if (p.cuesToRekordbox.size() == 1) {
                const CueEdit &edit = p.cuesToRekordbox.front();
                expect(edit.header.checkedByDefault, "d: the row is ticked:" + all);
                expect(has(edit.plan.cuesToApply, hot(2, 20000)) && has(edit.plan.cuesToApply, hot(1, 15000))
                           && !has(edit.plan.cuesToApply, hot(1, 10000)),
                       "d: rekordbox gets pad 2 and keeps its pad 1 at 0:15:" + all);
            }
        }
        assert(failed == 0);
        std::cout << "the merge's partial writes hold out no ordinary track OK\n";
    }

    // #516 round 6 (review 5, S1): a loop made in rekordbox (pad 2 at
    // 2:00.000) and one on the player (pad 4 at 2:00.100) after the
    // record. The merge would write each onto the other side, beside the
    // other's: one loop twice on two pads, which the next visit holds out
    // as loops too close to tell apart. Rule 3 reads loops at the pair's
    // tolerance, so nothing is written and the track is held out now.
    {
        const World recorded = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        World w = recorded;
        w.rekordbox[0].cues.push_back(hotLoop(2, 120000, 122000));
        w.engine[0].cues.push_back(hotLoop(4, 120100, 122100));
        const auto p = plan(w, baselineOf(recorded));
        const auto twoLoops = [](const std::vector<CuePoint> &cues) {
            return std::count_if(cues.begin(), cues.end(), [](const CuePoint &c) {
                       return c.kind == CuePoint::Kind::Hot && c.isLoop && c.positionMs >= 120000 && c.positionMs <= 120100;
                   }) > 1;
        };
        bool twice = false;
        for (const auto *rows : {&p.cuesToEngine, &p.cuesToRekordbox}) {
            for (const auto &edit : *rows) {
                if (twoLoops(edit.plan.cuesToApply)) {
                    twice = true;
                    std::cerr << "FAILED loops 100 ms apart: a write puts both on one side: " << edit.header.reasonText
                              << "\n";
                }
            }
        }
        const bool held = std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(), [](const EngineOwnItem &kept) {
            return kept.header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut;
        });
        if (twice || !held) {
            std::cerr << "FAILED loops 100 ms apart: " << (held ? "held out" : "not held out") << "\n";
            return 1;
        }
        // Round 7 (review 6, M1): two loops, not one twice. The text names
        // both, pads and places, and gives no advice to delete either.
        for (const EngineOwnItem &kept : p.engineOwnKept) {
            const std::string &text = kept.header.reasonText;
            const bool named = text.find("loops on pads 2 (2:00.000 to 2:02.000) and 4 (2:00.100 to 2:02.100) would be "
                                         "too close together for Seabass to tell apart")
                != std::string::npos;
            if (!named || text.find("elete") != std::string::npos || text.find("twice") != std::string::npos) {
                std::cerr << "FAILED loops 100 ms apart: said as \"" << text << "\"\n";
                return 1;
            }
        }
        std::cout << "loops 100 ms apart are not written beside each other OK\n";
    }

    // R equals E: nothing, with or without a baseline.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}, 3)};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}, 3)};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        w.importKey = {{"e1", 14204}};
        const auto base = baselineOf(w);
        const auto p = plan(w, base);
        assert(p.empty());
        assert(p.hasBaseline && p.baselineSequence == 14204 && p.currentSequence == 15132);
        assert(p.engineOwnKept.empty());
        assert(plan(w, std::nullopt).empty());
        std::cout << "level OK\n";
    }

    // One file spelled in two letter cases (#86, SHAKEDOWN_8): rekordbox
    // lists "Akki (De)", the stick and Engine "AKKI (DE)". matchTracks pairs
    // by the exact path and leaves the two apart, but the planner files
    // every row under its path key, so they still meet: level, not an add
    // and a removal.
    {
        World w;
        w.rekordbox = {rb("1", "Contents/Akki (De)/Midnight/01 Midnight.mp3", {{"P", 0}}, 3)};
        w.engine = {en("e1", "Contents/AKKI (DE)/Midnight/01 Midnight.mp3", {{"P", 0}}, 3)};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        w.importKey = {{"e1", 14204}};
        assert(plan(w, baselineOf(w)).empty());
        assert(plan(w, std::nullopt).empty());
        std::cout << "one file in two letter cases is level OK\n";
    }

    // #324: a membership edit carries Engine's own titles of the playlist,
    // so a title holding "/" is written by id. rekordbox's reader gave no
    // titles here, so they cannot be where the edit's titles come from.
    {
        World w;
        w.readerGivesTitles = false;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.rekordboxPlaylists = {{"A/B", false, 1}};
        w.enginePlaylists = {EnginePlaylistInfo{"A/B", false, 1, {"A/B"}}};
        w.importKey = {{"e1", 14204}};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3", {{"A/B", 0}}));
        w.engine.push_back(en("e2", "Music/B.mp3"));
        w.importKey["e2"] = 14204;
        const auto p = plan(w, base);
        assert(p.membership.size() == 1);
        const auto &edit = p.membership[0];
        assert(edit.playlistPath == "A/B");
        assert((edit.engineTitles == std::vector<std::string>{"A/B"}));
        std::cout << "membership edit carries Engine DJ's titles OK\n";
    }

    // #324: no titles for a playlist rekordbox made in this sync (Engine has
    // nothing at its path), so the edit is written by path.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {EnginePlaylistInfo{"P", false, 1, {"P"}}};
        w.importKey = {{"e1", 14204}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}, {"N/M", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}, {"N/M", false, 2}};
        const auto p = plan(w, base);
        assert(!p.playlistsToCreate.empty());
        assert(!p.membership.empty());
        for (const auto &edit : p.membership) {
            assert(edit.engineTitles.empty());
        }
        std::cout << "created playlist: no Engine DJ titles OK\n";
    }

    // #324: no titles for a playlist renamed in this sync, nor for one
    // moved by a parent's rename.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}, {"F/X", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}, {"F/X", 0}})};
        w.rekordboxPlaylists = {{"Old", false, 1}, {"F", true, 2}, {"F/X", false, 3}};
        w.enginePlaylists = {EnginePlaylistInfo{"Old", false, 1, {"Old"}}, EnginePlaylistInfo{"F", true, 1, {"F"}},
                             EnginePlaylistInfo{"F/X", false, 1, {"F", "X"}}};
        w.importKey = {{"e1", 14204}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}, {"G/X", 0}}), rb("2", "Music/B.mp3", {{"New", 0}, {"G/X", 0}})};
        w.rekordboxPlaylists = {{"New", false, 1}, {"G", true, 2}, {"G/X", false, 3}};
        w.engine.push_back(en("e2", "Music/B.mp3"));
        w.importKey["e2"] = 14204;
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 2);
        assert(!p.membership.empty());
        for (const auto &edit : p.membership) {
            assert(edit.engineTitles.empty());
        }
        std::cout << "renamed or moved playlist: no Engine DJ titles OK\n";
    }

    // #324: rekordbox renames folder X to A, so its B spells "A/B", which
    // Engine's unrelated top-level "A/B" already spells. After the rename
    // Engine holds two at that path: no titles, so the writer refuses on
    // the path instead of writing to the wrong one.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"X/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"X/B", 0}, {"A/B", 0}})};
        w.rekordboxPlaylists = {{"X", true, 1}, {"X/B", false, 2, 1}};
        w.enginePlaylists = {EnginePlaylistInfo{"X", true, 1, {"X"}}, EnginePlaylistInfo{"X/B", false, 1, {"X", "B"}},
                             EnginePlaylistInfo{"A/B", false, 1, {"A/B"}}};
        w.importKey = {{"e1", 14204}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}}), rb("2", "Music/B.mp3", {{"A/B", 0}})};
        w.rekordboxPlaylists = {{"A", true, 1}, {"A/B", false, 2, 1}};
        w.engine.push_back(en("e2", "Music/B.mp3"));
        w.importKey["e2"] = 14204;
        const auto p = plan(w, base);
        assert(!p.playlistsToRename.empty());
        assert(!p.membership.empty());
        for (const auto &edit : p.membership) {
            assert(edit.engineTitles.empty());
        }
        std::cout << "rename onto a twin's path: no Engine DJ titles OK\n";
    }

    // B equals E, rekordbox added a track: add, checked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3"));
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 1);
        const auto &add = p.tracksToAdd[0];
        assert(add.header.key == "track:music/b.mp3");
        assert(add.header.checkedByDefault && !add.header.conflict);
        assert(add.header.reason == EngineUpdateReason::RekordboxAdded);
        assert(add.header.reasonText == "rekordbox added this track" + Since);
        assert(add.stickRelativePath == "Music/B.mp3" && add.rekordbox.sourceId == "2");
        assert(add.header.dependsOn.empty());
        assert(p.conflicts.empty() && p.tracksToRemove.empty() && p.membership.empty());
        std::cout << "track added in rekordbox OK\n";
    }

    // #506: a new track whose artist, album or key export.pdb could not
    // read would go into Engine without it, and no later Sync compares
    // those names: offered unticked, saying so, and its place in a
    // playlist with it. The other new track stays ticked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3", {{"P", 1}}));
        w.rekordbox.back().namesUnread = true;
        w.rekordbox.push_back(rb("3", "Music/C.mp3"));
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 2);
        for (const auto &add : p.tracksToAdd) {
            const bool unread = add.rekordbox.sourceId == "2";
            assert(add.header.checkedByDefault == !unread);
            assert((add.header.reasonText.find("could not be read") != std::string::npos) == unread);
        }
        const auto unreadAdd = std::find_if(p.tracksToAdd.begin(), p.tracksToAdd.end(),
                                            [](const TrackToAdd &a) { return a.rekordbox.sourceId == "2"; });
        assert(unreadAdd->header.reasonText
               == "rekordbox added this track" + Since
                      + ". Its title, artist, album or key could not be read from export.pdb, so Engine DJ would get it "
                        "without them, and no later Sync puts them in. Export your library from rekordbox again, or "
                        "tick it to add it as it is.");
        assert(p.membership.size() == 1 && !p.membership[0].header.checkedByDefault);
        std::cout << "new track with unread names offered unticked OK\n";
    }

    // #508: the same for a new track whose cover export.pdb could not
    // read: Engine would get it without one, and no later Sync compares
    // covers. Both unread: one sentence for both.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3", {{"P", 1}}));
        w.rekordbox.back().artworkUnread = true;
        w.rekordbox.push_back(rb("3", "Music/C.mp3"));
        w.rekordbox.back().artworkUnread = true;
        w.rekordbox.back().namesUnread = true;
        w.rekordbox.push_back(rb("4", "Music/D.mp3"));
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 3);
        for (const auto &add : p.tracksToAdd) {
            const std::string &id = add.rekordbox.sourceId;
            assert(add.header.checkedByDefault == (id == "4"));
            const std::string &said = add.header.reasonText;
            if (id == "2") {
                assert(said
                       == "rekordbox added this track" + Since
                              + ". Its cover could not be read from export.pdb, so Engine DJ would get it without "
                                "one, and no later Sync puts it in. Export your library from rekordbox again, or "
                                "tick it to add it as it is.");
            } else if (id == "3") {
                assert(said
                       == "rekordbox added this track" + Since
                              + ". Its title, artist, album or key and its cover could not be read from export.pdb, "
                                "so Engine DJ would get it without them, and no later Sync puts them in. Export your "
                                "library from rekordbox again, or tick it to add it as it is.");
            } else {
                assert(said.find("could not be read") == std::string::npos);
            }
        }
        assert(p.membership.size() == 1 && !p.membership[0].header.checkedByDefault);
        std::cout << "new track with an unread cover offered unticked OK\n";
    }

    // #508, the review's N4: a new track whose comment export.pdb could
    // not read goes in without one. A later Sync that reads it offers it,
    // so the add stays ticked, and says so.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3"));
        w.rekordbox.back().commentUnread = true;
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].header.checkedByDefault);
        const std::string &said = p.tracksToAdd[0].header.reasonText;
        if (said
            != "rekordbox added this track" + Since
                   + ". Its comment could not be read from export.pdb, so Engine DJ gets it without one until a later "
                     "Sync reads it. Export your library from rekordbox again to have it now.") {
            std::cerr << "said: " << said << "\n";
            assert(false && "a new track with an unread comment says so");
        }
        std::cout << "new track with an unread comment said OK\n";
    }

    // #508, the review's R5: that track was saved without a record row,
    // and the next Sync reads its comment. The stick has a record, the
    // track has none in it: said so, not "no earlier record of this stick".
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        const auto base = baselineOf(w);
        w.rekordbox.push_back(rb("2", "Music/B.mp3"));
        w.rekordbox.back().comment = "bc";
        w.engine.push_back(en("e2", "Music/B.mp3"));
        w.rekordbox.back().rating = 3;
        const auto p = plan(w, base);
        std::size_t said = 0;
        for (const auto &m : p.metadataToEngine) {
            if (m.pathKey != "music/b.mp3") {
                continue;
            }
            ++said;
            std::cerr << "  said: " << m.header.reasonText << "\n";
            assert(m.header.reasonText.rfind("No earlier record of this track: ", 0) == 0
                   && "a stick with a record says the track has none in it");
        }
        assert(said == 2 && "precondition: its comment and rating are offered");
        std::cout << "a track the record lacks on a stick with one said as the track's OK\n";
    }

    // B equals E, rekordbox removed a track: removal, checked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3", {{"P", 0}})};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox.pop_back();
        const auto p = plan(w, base);
        assert(p.tracksToRemove.size() == 1);
        const auto &rm = p.tracksToRemove[0];
        assert(rm.header.key == "track:music/b.mp3" && rm.header.checkedByDefault && !rm.header.conflict);
        assert(rm.header.reason == EngineUpdateReason::RekordboxRemoved);
        assert(rm.header.reasonText == "rekordbox removed this track" + Since);
        assert(rm.engine.sourceId == "e2" && rm.playlistCount == 1);
        // Its membership goes with the row, not as a row of its own.
        assert(p.membership.empty() && p.conflicts.empty());
        std::cout << "track removed in rekordbox, with a baseline OK\n";
    }

    // No baseline: an imported Engine row rekordbox does not list is a
    // conflict, one with pdbImportKey 0 is Engine's own; additions checked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("4", "Music/D.mp3")};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3"), en("e3", "Music/C.mp3")};
        w.importKey = {{"e1", 14204}, {"e2", 14204}, {"e3", 0}};
        const auto p = plan(w, std::nullopt);
        assert(!p.hasBaseline);
        assert(p.tracksToRemove.empty());
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "track:music/b.mp3" && c.header.conflict && !c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::NoBaselineImportedRow);
        assert(c.header.reasonText
               == "Engine DJ imported this track from rekordbox, which no longer lists it; no earlier record says "
                  "whether it was removed there");
        assert(c.rekordboxChoice.size() == 1 && c.engineChoice.empty());
        assert(c.rekordboxSide == "Remove this track from Engine DJ" && c.engineSide == "Keep it in Engine DJ");
        assert(std::get<TrackToRemove>(c.rekordboxChoice[0]).engine.sourceId == "e2");
        assert(p.engineOwnKept.size() == 1);
        assert(p.engineOwnKept[0].header.key == "track:music/c.mp3");
        assert(p.engineOwnKept[0].header.reason == EngineUpdateReason::NoBaselineEngineOnly);
        assert(p.engineOwnKept[0].header.reasonText == "Engine DJ's own track: no rekordbox import put it there");
        assert(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].header.key == "track:music/d.mp3");
        assert(p.tracksToAdd[0].header.checkedByDefault);
        assert(p.tracksToAdd[0].header.reason == EngineUpdateReason::NoBaselineAddition);
        assert(p.tracksToAdd[0].header.reasonText
               == "No earlier record of this stick: rekordbox lists this track and Engine DJ does not");
        std::cout << "no baseline: removal conflict, Engine DJ's own kept, addition checked OK\n";
    }

    // B equals R, E differs: Engine's own, kept, nothing to write.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        const auto base = baselineOf(w);
        w.engine.push_back(en("e9", "Music/E.mp3"));
        w.importKey = {{"e9", 14204}};  // imported or not, B decides
        const auto p = plan(w, base);
        assert(p.empty());
        assert(p.engineOwnKept.size() == 1);
        assert(p.engineOwnKept[0].header.key == "track:music/e.mp3");
        assert(p.engineOwnKept[0].header.reason == EngineUpdateReason::EngineOwn);
        assert(p.engineOwnKept[0].header.reasonText == "Engine DJ added this track after Seabass last recorded the stick");
        assert(p.engineOwnKept[0].engine.sourceId == "e9");
        std::cout << "Engine DJ's own kept OK\n";
    }

    // A record an older Seabass left behind: what differs on rekordbox's
    // side may be Seabass's own, and Engine's the DJ's since. What takes out,
    // renames or reorders is asked, what adds is ticked, and rekordbox is
    // never named alone.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}, {"Mix", 0}, {"Row", 0}}),
                       rb("2", "Music/B.mp3", {{"Mix", 1}, {"Row", 1}}), rb("3", "Music/C.mp3", {{"Row", 2}}),
                       rb("4", "Music/D.mp3", {{"Gone", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}, {"Mix", 0}, {"Row", 0}}),
                    en("e2", "Music/B.mp3", {{"Mix", 1}, {"Row", 1}}), en("e3", "Music/C.mp3", {{"Row", 2}}),
                    en("e4", "Music/D.mp3", {{"Gone", 0}})};
        w.rekordboxPlaylists = {{"Old", false, 1}, {"Mix", false, 2}, {"Row", false, 3}, {"Gone", false, 4}};
        w.enginePlaylists = {{"Old", false, 1}, {"Mix", false, 1}, {"Row", false, 1}, {"Gone", false, 1}};
        auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}, {"Mix", 0}, {"Row", 2}}),
                       rb("2", "Music/B.mp3", {{"Row", 0}}), rb("3", "Music/C.mp3", {{"Row", 1}, {"Mix", 1}}),
                       rb("5", "Music/E.mp3", {{"Made", 0}})};
        w.rekordboxPlaylists = {{"New", false, 1}, {"Mix", false, 2}, {"Row", false, 3}, {"Made", false, 5}};
        const auto known = plan(w, base);
        assert(known.conflicts.empty() && !known.authorUnknown);
        assert(known.playlistsToRename.size() == 1 && known.playlistsToDelete.size() == 1
               && known.tracksToRemove.size() == 1);
        base.authorUnknown = true;
        const auto p = plan(w, base);
        assert(p.authorUnknown);
        assert(p.playlistsToRename.empty() && p.playlistsToDelete.empty() && p.tracksToRemove.empty());
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].header.checkedByDefault);
        assert(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].header.checkedByDefault);
        assert(p.membership.size() == 2);
        for (const auto &edit : p.membership) {
            assert(edit.kind == MembershipEdit::Kind::Add && edit.header.checkedByDefault);
        }
        std::map<std::string, const EngineUpdateConflict *> asked;
        for (const auto &conflict : p.conflicts) {
            assert(conflict.header.reason == EngineUpdateReason::OriginUnknown && conflict.header.conflict);
            assert(!conflict.header.checkedByDefault && conflict.engineChoice.empty());
            assert(!conflict.rekordboxSide.empty() && !conflict.engineSide.empty());
            assert(conflict.header.reasonText.rfind("rekordbox ", 0) != 0
                   || conflict.header.reasonText.rfind("rekordbox or an older Seabass ", 0) == 0);
            asked[conflict.header.key] = &conflict;
        }
        assert(asked.size() == 5 && p.conflicts.size() == 5);
        assert(std::holds_alternative<PlaylistRename>(asked.at("playlist:1")->rekordboxChoice.at(0)));
        assert(std::holds_alternative<PlaylistDelete>(asked.at("playlist:4")->rekordboxChoice.at(0)));
        assert(std::holds_alternative<TrackToRemove>(asked.at("track:music/d.mp3")->rekordboxChoice.at(0)));
        assert(asked.at("track:music/d.mp3")->pathKey == "music/d.mp3");
        const auto &member = *asked.at("member:2:music/b.mp3");
        assert(member.rekordboxChoice.size() == 1 && member.pathKey == "music/b.mp3");
        // One question for the playlist's order, with every move of it.
        const auto &order = *asked.at("order:3");
        assert(order.rekordboxChoice.size() == 2);
        assert(std::get<MembershipEdit>(order.rekordboxChoice[0]).kind == MembershipEdit::Kind::Remove);
        assert(std::get<MembershipEdit>(order.rekordboxChoice[1]).kind == MembershipEdit::Kind::Add);
        // Left out once, a question stays out as any other.
        base.declined["playlist:1"] = asked.at("playlist:1")->header.rekordboxState;
        const auto again = plan(w, base);
        assert(again.conflicts.size() == 4);
        std::cout << "a record that cannot say who changed something asks OK\n";
    }

    // A playlist renamed in rekordbox, by its id; a renamed folder takes
    // its playlist along without a row of its own.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}, {"F/X", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}, {"F/X", 0}})};
        w.rekordboxPlaylists = {{"Old", false, 1}, {"F", true, 2}, {"F/X", false, 3}};
        w.enginePlaylists = {{"Old", false, 1}, {"F", true, 1}, {"F/X", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}, {"G/X", 0}})};
        w.rekordboxPlaylists = {{"New", false, 1}, {"G", true, 2}, {"G/X", false, 3}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 2);
        assert(p.playlistsToRename[0].header.key == "playlist:1");
        assert(p.playlistsToRename[0].fromPath == "Old" && p.playlistsToRename[0].toPath == "New");
        assert(p.playlistsToRename[0].header.checkedByDefault);
        assert(p.playlistsToRename[0].header.reason == EngineUpdateReason::RekordboxRenamed);
        assert(p.playlistsToRename[0].header.reasonText
               == "rekordbox renamed this playlist from \"Old\" to \"New\"" + Since);
        assert(p.playlistsToRename[1].header.key == "playlist:2");
        assert(p.playlistsToRename[1].fromPath == "F" && p.playlistsToRename[1].toPath == "G");
        assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.membership.empty());
        assert(p.conflicts.empty() && p.engineOwnKept.empty());
        World after = w;
        apply(after, p);
        assert(engineOrder(after, "New") == Deps{"music/a.mp3"});
        assert(engineOrder(after, "G/X") == Deps{"music/a.mp3"});
        assert(plan(after, base).empty());
        std::cout << "playlist renamed by id OK\n";
    }

    // A rename carries rekordbox's titles, a "/" in one included (#324).
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        w.rekordboxPlaylists = {{"Old", false, 1, 0, "Old", 0, {"Old"}}};
        w.enginePlaylists = {{"Old", false, 1, {"Old"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"Iranian Chillout / Isfahan", false, 1, 0, "Iranian Chillout / Isfahan", 0,
                                 {"Iranian Chillout / Isfahan"}}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].toPath == "Iranian Chillout / Isfahan");
        assert((p.playlistsToRename[0].toTitles == std::vector<std::string>{"Iranian Chillout / Isfahan"}));

        // A move into a folder with a "/" in its title.
        World m;
        m.rekordbox = w.rekordbox;
        m.engine = w.engine;
        m.rekordboxPlaylists = {{"A / B", true, 2, 0, "A / B", 0, {"A / B"}}, {"Old", false, 1, 0, "Old", 1, {"Old"}}};
        m.enginePlaylists = {{"A / B", true, 1, {"A / B"}}, {"Old", false, 1, {"Old"}}};
        const auto moveBase = baselineOf(m);
        m.rekordboxPlaylists = {{"A / B", true, 2, 0, "A / B", 0, {"A / B"}},
                                {"A / B/Old", false, 1, 2, "Old", 0, {"A / B", "Old"}}};
        const auto q = plan(m, moveBase);
        assert(q.playlistsToRename.size() == 1 && q.playlistsToRename[0].toPath == "A / B/Old");
        assert((q.playlistsToRename[0].toTitles == std::vector<std::string>{"A / B", "Old"}));
        std::cout << "a rename carries the playlist's own titles OK\n";
    }

    // #99, as the TESTSHARK round found it: the record holds rekordbox
    // playlist 2 as "T73 Delete Me" with A and B. The DJ deleted it in
    // rekordbox and exported a new, unrelated "T73 New" with C and D, and
    // rekordbox gave the new one id 2. Both lists hold tracks and share
    // none, and Engine's "T73 Delete Me" is as recorded: the old playlist
    // is deleted and the new one created, two items: the create under the
    // id, the delete under a key of the plan's own that no record holds.
    // Saved, the record is rekordbox's and the next analysis offers
    // nothing.
    const auto issueWorld = [](bool engineChanged, int engineCopies) {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"T73 Delete Me", 0}}), rb("2", "Music/B.mp3", {{"T73 Delete Me", 1}}),
                       rb("3", "Music/C.mp3"), rb("4", "Music/D.mp3"), rb("5", "Music/E.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"T73 Delete Me", 0}}), en("e2", "Music/B.mp3", {{"T73 Delete Me", 1}}),
                    en("e3", "Music/C.mp3"), en("e4", "Music/D.mp3"), en("e5", "Music/E.mp3")};
        w.rekordboxPlaylists = {{"T73 Delete Me", false, 2}};
        w.enginePlaylists = {{"T73 Delete Me", false, engineCopies}};
        const auto base = baselineOf(w);
        if (engineChanged) {
            w.engine[4].playlists = {{"T73 Delete Me", 2}};  // Engine DJ added E since the record
        }
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3"), rb("3", "Music/C.mp3", {{"T73 New", 0}}),
                       rb("4", "Music/D.mp3", {{"T73 New", 1}}), rb("5", "Music/E.mp3")};
        w.rekordboxPlaylists = {{"T73 New", false, 2}};
        return std::make_pair(w, base);
    };
    {
        const auto [w, base] = issueWorld(false, 1);
        const auto p = plan(w, base);
        assert(p.playlistsToRename.empty() && "an id rekordbox gave to another playlist is not a rename");
        assert(p.playlistsToDelete.size() == 1);
        const auto &del = p.playlistsToDelete[0];
        assert(del.path == "T73 Delete Me" && del.pdbId == 2 && !del.folder && del.engineMembers == 2);
        assert(del.members.size() == 2 && del.members[0] != del.members[1] && "and which they are (#651)");
        assert(del.header.key == "reused:2:T73 Delete Me" && del.header.checkedByDefault && !del.header.conflict);
        assert(!parseItemKey(del.header.key) && "the plan's own key, outside the file's grammar");
        assert(del.header.dependsOn.empty());
        assert(del.header.reason == EngineUpdateReason::RekordboxRemoved);
        assert(del.header.reasonText == "rekordbox deleted this playlist" + Since);
        assert(p.playlistsToCreate.size() == 1);
        const auto &create = p.playlistsToCreate[0];
        assert(create.path == "T73 New" && create.pdbId == 2 && !create.folder);
        assert(create.header.key == "playlist:2" && create.header.checkedByDefault);
        assert(create.header.reason == EngineUpdateReason::RekordboxAdded);
        assert(create.header.dependsOn.empty());
        // The new tracks into the new playlist, each a row under the id;
        // the delete takes the old playlist's tracks with it.
        assert(p.membership.size() == 2);
        std::multiset<std::string> edits;
        for (const auto &m : p.membership) {
            assert(m.header.dependsOn == Deps{"playlist:2"} && m.header.checkedByDefault);
            edits.insert((m.kind == MembershipEdit::Kind::Add ? "+" : "-") + m.playlistPath + ":" + m.pathKey);
        }
        assert((edits == std::multiset<std::string>{"+T73 New:music/c.mp3", "+T73 New:music/d.mp3"}));
        assert(p.conflicts.empty() && p.engineOwnKept.empty());

        World after = w;
        apply(after, p);
        assert(engineOrder(after, "T73 New") == (Deps{"music/c.mp3", "music/d.mp3"}));
        assert(!hasPlaylist(after, "T73 Delete Me"));
        const auto record = recordAfterSave(base, w, p);
        assert(recorded(record, 2) && recorded(record, 2)->path == "T73 New");
        assert(recorded(record, 2)->members == (Deps{"music/c.mp3", "music/d.mp3"}));
        assert(keysOfTheFileGrammar(record));
        assert(plan(after, record).empty() && "the next analysis offers nothing");

        // Every membership row unticked: a new, empty "T73 New", none of
        // A and B in it, and "T73 Delete Me" gone.
        EngineUpdateProposal playlistsOnly = p;
        playlistsOnly.membership.clear();
        World bare = w;
        apply(bare, playlistsOnly);
        assert(engineOrder(bare, "T73 New").empty() && hasPlaylist(bare, "T73 New"));
        assert(!hasPlaylist(bare, "T73 Delete Me"));
        std::cout << "a reused playlist id, no track in common: delete and create, the record right after (#99) OK\n";
    }

    // #99: the pair declined, the delete and the create unticked. Engine
    // keeps "T73 Delete Me"; the record holds nothing under id 2 (the old
    // playlist is gone from rekordbox, and the create was declined) and
    // only the create's decline, so the next analysis lists "T73 Delete
    // Me" as Engine's own and keeps the create out while rekordbox's
    // playlist is as declined. When rekordbox renames it, the create comes
    // back, never a rename of the old playlist, never its delete.
    {
        const auto [w, base] = issueWorld(false, 1);
        const auto p = plan(w, base);
        const std::string oldKey = p.playlistsToDelete.at(0).header.key;
        const auto record = recordAfterSave(base, w, p, {"playlist:2", oldKey});
        assert(!recorded(record, 2) && "neither item of the id recorded");
        assert(record.declined.count("playlist:2") == 1 && record.declined.size() == 1);
        assert(keysOfTheFileGrammar(record));
        const auto again = plan(w, record);
        assert(again.playlistsToRename.empty() && again.playlistsToCreate.empty() && again.playlistsToDelete.empty());
        assert(again.membership.empty() && again.conflicts.empty());
        assert(again.engineOwnKept.size() == 1 && again.engineOwnKept[0].engineOnlyPlaylist
               && again.engineOwnKept[0].playlistPath == "T73 Delete Me" && again.engineOwnKept[0].trackCount == 2);

        World renamed = w;
        renamed.rekordbox[2].playlists = {{"T73 New2", 0}};
        renamed.rekordbox[3].playlists = {{"T73 New2", 1}};
        renamed.rekordboxPlaylists = {{"T73 New2", false, 2}};
        const auto later = plan(renamed, record);
        assert(later.playlistsToRename.empty() && "never a rename of the old playlist");
        assert(later.playlistsToDelete.empty() && "the old playlist is Engine DJ's own now");
        assert(later.playlistsToCreate.size() == 1 && later.playlistsToCreate[0].path == "T73 New2");
        assert(later.playlistsToCreate[0].header.checkedByDefault);
        assert(later.playlistsToCreate[0].header.reason == EngineUpdateReason::RekordboxAdded);
        std::cout << "a declined delete and create: Engine DJ keeps the old playlist as its own, the record neither "
                     "(#99) OK\n";
    }

    // #99, the defect the reviews left open: the pair saved with part of
    // it unticked. The old playlist's item is the plan's own; the record
    // never holds it, so nothing of "T73 Delete Me" lands under the new
    // playlist. Each variant is saved (Engine as the ticked rows leave it,
    // the record as the page makes it), then rekordbox puts A, one of the
    // old playlist's tracks, into "T73 New": the add is offered, ticked,
    // and nothing says Engine took A out.
    // The old playlist has no rows of its own but its delete (its tracks
    // go with it), so the reviews' "its remove rows unticked" is the
    // Membership section unticked:
    //   membership: the whole Membership section unticked;
    //   old: the old playlist's delete unticked, the create ticked;
    //   new: the create unticked, the delete ticked;
    //   both: the delete and the create unticked.
    {
        const auto [w, base] = issueWorld(false, 1);
        const auto p = plan(w, base);
        assert(p.playlistsToDelete.size() == 1 && p.playlistsToCreate.size() == 1);
        const std::string oldKey = p.playlistsToDelete[0].header.key;
        const std::string newKey = p.playlistsToCreate[0].header.key;
        assert(newKey == "playlist:2");
        std::set<std::string> membership;
        for (const auto &m : p.membership) {
            membership.insert(m.header.key);
            assert(m.playlistPath != "T73 Delete Me" && "the old playlist has no rows of its own");
        }
        struct Variant
        {
            const char *what;
            std::set<std::string> unticked;
            bool oldDeleted;
            bool newCreated;
        };
        const std::vector<Variant> variants = {
            {"membership", membership, true, true},
            {"old", {oldKey}, false, true},
            {"new", {newKey}, true, false},
            {"both", {oldKey, newKey}, false, false},
        };
        for (const auto &v : variants) {
            std::cout << "  #99 saved with " << v.what << " unticked\n";
            World after = w;
            apply(after, tickedOnly(p, v.unticked));
            if (hasPlaylist(after, "T73 Delete Me") == v.oldDeleted || hasPlaylist(after, "T73 New") != v.newCreated) {
                std::cerr << "FAIL (" << v.what << "): Engine DJ has \"T73 Delete Me\" "
                          << hasPlaylist(after, "T73 Delete Me") << ", \"T73 New\" " << hasPlaylist(after, "T73 New")
                          << "\n";
            }
            assert(hasPlaylist(after, "T73 Delete Me") != v.oldDeleted);
            assert(hasPlaylist(after, "T73 New") == v.newCreated);
            const auto record = recordAfterSave(base, w, p, v.unticked);
            assert(keysOfTheFileGrammar(record));
            // The record holds rekordbox's playlist 2 or nothing under the
            // id, never the old playlist or its tracks.
            const auto *two = recorded(record, 2);
            assert(!two || two->path == "T73 New");
            if (two) {
                for (const auto &member : two->members) {
                    if (member == "music/a.mp3" || member == "music/b.mp3") {
                        std::cerr << "FAIL (" << v.what << "): the record holds " << member << " under \"T73 New\"\n";
                    }
                    assert(member != "music/a.mp3" && member != "music/b.mp3");
                }
            }
            assert(!two == !v.newCreated && "the create unticked: no record of the id");

            // The next analysis, nothing changed since: nothing of the
            // old playlist offered again, no conflict, no rename; left on
            // Engine, it is Engine's own playlist.
            const auto next = plan(after, record);
            assert(next.conflicts.empty() && next.playlistsToRename.empty() && next.playlistsToDelete.empty());
            assert(next.playlistsToCreate.empty() && "a declined create stays out");
            const bool oldListed = std::any_of(next.engineOwnKept.begin(), next.engineOwnKept.end(), [](const auto &k) {
                return k.engineOnlyPlaylist && k.playlistPath == "T73 Delete Me";
            });
            assert(oldListed == !v.oldDeleted && "left on Engine DJ, the old playlist is Engine DJ's own");

            // rekordbox puts A into "T73 New" (when Engine has it).
            if (!v.newCreated) {
                continue;
            }
            World added = after;
            added.rekordbox[0].playlists = {{"T73 New", 2}};
            const auto withA = plan(added, record);
            bool offered = false;
            for (const auto &m : withA.membership) {
                if (m.kind == MembershipEdit::Kind::Add && m.pathKey == "music/a.mp3" && m.playlistPath == "T73 New") {
                    offered = m.header.checkedByDefault && m.header.reason == EngineUpdateReason::RekordboxAdded;
                }
            }
            for (const auto &k : withA.engineOwnKept) {
                if (k.header.key == "member:2:music/a.mp3") {
                    std::cerr << "FAIL (" << v.what << "): \"" << k.header.reasonText << "\"\n";
                }
                assert(k.header.key != "member:2:music/a.mp3" && "nothing says Engine DJ took A out");
            }
            assert(offered && "the add of A is offered, ticked");
        }
        std::cout << "a reused id saved with parts unticked: the old playlist never in the record, a later add "
                     "offered (#99) OK\n";
    }

    // #99, declines recorded for the old playlist's id. A declined entry
    // matches on its key and rekordbox's state, and neither names the
    // playlist, so the new item under the id must not inherit them.
    //   a: the record declines the add of z into Warmup (rekordbox's
    //      Warmup held z and x, Engine's x). rekordbox then deletes Warmup
    //      and gives id 5 to Peak, z and w. The record alone shares nothing
    //      with Peak, but rekordbox's Warmup did hold z: not certain, so
    //      the id pairs as before this rule, a rename, the decline the
    //      same playlist's (a rename keeps it). Without the decline, the
    //      rule applies.
    //   b: the record declines a rename of Warmup to Peak, and the order
    //      of 5. rekordbox's Peak now holds only w: delete and create, the
    //      create offered and ticked (the old decline matches its state,
    //      "list:Peak", but is another item's), the order not suppressed,
    //      and the record after the save holds no decline under 5.
    {
        const auto world = [](bool declinedZ) {
            World w;
            w.rekordbox = {rb("1", "Music/X.mp3", {{"Warmup", 0}}), rb("2", "Music/Z.mp3"), rb("3", "Music/W.mp3")};
            w.engine = {en("e1", "Music/X.mp3", {{"Warmup", 0}}), en("e2", "Music/Z.mp3"), en("e3", "Music/W.mp3")};
            w.rekordboxPlaylists = {{"Warmup", false, 5}};
            w.enginePlaylists = {{"Warmup", false, 1}};
            auto base = baselineOf(w);
            if (declinedZ) {
                base.declined["member:5:music/z.mp3"] = engineUpdateStateHash("member:in:after:");
            }
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists = {{"Peak", 0}};
            w.rekordbox[2].playlists = {{"Peak", 1}};
            w.rekordboxPlaylists = {{"Peak", false, 5}};
            return std::make_pair(w, base);
        };
        {
            const auto [w, base] = world(true);
            const auto p = plan(w, base);
            if (!p.playlistsToCreate.empty()) {
                std::cerr << "FAIL: a playlist rekordbox held z in is taken as unrelated to one holding z\n";
            }
            assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "Warmup"
                   && p.playlistsToRename[0].toPath == "Peak");
            assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty());
            assert(std::count(p.declinedSuppressed.begin(), p.declinedSuppressed.end(), "member:5:music/z.mp3") == 1
                   && "the same playlist renamed keeps its decline, as before this rule");
            assert(p.declinedBefore == 1);
        }
        {
            const auto [w, base] = world(false);
            const auto p = plan(w, base);
            assert(p.playlistsToDelete.size() == 1 && p.playlistsToCreate.size() == 1 && p.playlistsToRename.empty());
        }
        {
            World w;
            w.rekordbox = {rb("1", "Music/X.mp3", {{"Warmup", 0}}), rb("2", "Music/W.mp3")};
            w.engine = {en("e1", "Music/X.mp3", {{"Warmup", 0}}), en("e2", "Music/W.mp3")};
            w.rekordboxPlaylists = {{"Warmup", false, 5}};
            w.enginePlaylists = {{"Warmup", false, 1}};
            auto base = baselineOf(w);
            base.declined["playlist:5"] = engineUpdateStateHash("list:Peak");
            base.declined["member:5:music/w.mp3"] = engineUpdateStateHash("member:in:after:");
            base.declined["order:5"] = "an order declined for Warmup";
            base.declined["rating:music/x.mp3"] = "kept";
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists = {{"Peak", 0}};
            w.rekordboxPlaylists = {{"Peak", false, 5}};
            // A declined member key the new list holds: rekordbox's Warmup
            // held w. Not certain, as in a: the id pairs as a rename, the
            // very rename the record declines, so it stays out.
            {
                const auto uncertain = plan(w, base);
                assert(uncertain.playlistsToCreate.empty() && uncertain.playlistsToDelete.empty());
                assert(uncertain.playlistsToRename.empty());
                assert(std::count(uncertain.declinedSuppressed.begin(), uncertain.declinedSuppressed.end(),
                                  "playlist:5")
                       == 1);
            }
            base.declined.erase("member:5:music/w.mp3");
            const auto p = plan(w, base);
            assert(p.playlistsToRename.empty() && p.playlistsToDelete.size() == 1);
            if (p.playlistsToCreate.size() != 1) {
                std::cerr << "FAIL: the create of Peak is suppressed by a decline recorded for Warmup\n";
            }
            assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "Peak");
            assert(p.playlistsToCreate[0].header.checkedByDefault);
            for (const auto &key : p.declinedSuppressed) {
                assert(key.rfind("playlist:5", 0) != 0 && key.rfind("member:5:", 0) != 0 && key.rfind("order:5", 0) != 0);
            }
            World after = w;
            apply(after, p);
            const auto record = recordAfterSave(base, w, p);
            assert(keysOfTheFileGrammar(record));
            for (const auto &[key, state] : record.declined) {
                if (key.rfind("playlist:5", 0) == 0 || key.rfind("member:5:", 0) == 0 || key.rfind("order:5", 0) == 0) {
                    std::cerr << "FAIL: the record carries the stale decline " << key << "\n";
                }
                assert(key.rfind("playlist:5", 0) != 0 && key.rfind("member:5:", 0) != 0 && key.rfind("order:5", 0) != 0);
            }
            assert(plan(after, record).empty());
        }
        std::cout << "declines recorded for a reused id: a rename where rekordbox's list held the track, never "
                     "inherited by the new item (#99) OK\n";
    }

    // #99, after the old playlist was left on Engine (its delete unticked):
    // rekordbox later makes a playlist at the old path again, id 9, with A
    // and E. Engine's leftover is paired with it by path (the planner's
    // rule for a playlist with no record), so A is level, E (rekordbox's)
    // is added, ticked, and B, which only Engine's copy holds and no
    // record says which side changed, is a conflict. Nothing written over
    // without asking.
    {
        const auto [w, base] = issueWorld(false, 1);
        const auto p = plan(w, base);
        const std::string oldKey = p.playlistsToDelete.at(0).header.key;
        World after = w;
        apply(after, tickedOnly(p, {oldKey}));
        const auto record = recordAfterSave(base, w, p, {oldKey});
        assert(hasPlaylist(after, "T73 Delete Me") && engineOrder(after, "T73 Delete Me").size() == 2);
        World again = after;
        again.rekordbox[0].playlists = {{"T73 Delete Me", 0}};
        again.rekordbox[4].playlists = {{"T73 Delete Me", 1}};
        again.rekordboxPlaylists.push_back({"T73 Delete Me", false, 9});
        const auto q = plan(again, record);
        for (const auto &m : q.membership) {
            std::cout << "  old path again: " << (m.kind == MembershipEdit::Kind::Add ? "add " : "remove ")
                      << m.playlistPath << ":" << m.pathKey << " " << (m.header.checkedByDefault ? "ticked" : "unticked")
                      << "\n";
        }
        for (const auto &c : q.conflicts) {
            std::cout << "  old path again: conflict " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        assert(q.playlistsToCreate.empty() && q.playlistsToRename.empty() && q.playlistsToDelete.empty());
        assert(q.membership.size() == 1 && q.membership[0].kind == MembershipEdit::Kind::Add);
        assert(q.membership[0].playlistPath == "T73 Delete Me" && q.membership[0].pathKey == "music/e.mp3");
        assert(q.membership[0].header.checkedByDefault);
        assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "member:9:music/b.mp3");
        assert(q.conflicts[0].header.reason == EngineUpdateReason::NoBaselineEngineMember);
        assert(q.engineOwnKept.empty() && "Engine DJ's leftover is rekordbox's playlist again, not Engine DJ's own");
        std::cout << "a playlist at the old path again takes Engine DJ's leftover: rekordbox's tracks added, Engine DJ's "
                     "own a conflict (#99) OK\n";
    }

    // #99, the known reading: a real rename in rekordbox ("Warmup" to
    // "Peak", id 5 kept) that also replaced every track cannot be told
    // from a deleted playlist whose id went to a new one. It is read as
    // Warmup deleted and Peak created: Engine's playlist loses its
    // identity and its place among its siblings. Accepted, pinned.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Warmup", 0}}), rb("2", "Music/B.mp3", {{"Warmup", 1}}),
                       rb("3", "Music/C.mp3"), rb("4", "Music/D.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"Warmup", 0}}), en("e2", "Music/B.mp3", {{"Warmup", 1}}),
                    en("e3", "Music/C.mp3"), en("e4", "Music/D.mp3")};
        w.rekordboxPlaylists = {{"Warmup", false, 5}};
        w.enginePlaylists = {{"Warmup", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox[0].playlists.clear();
        w.rekordbox[1].playlists.clear();
        w.rekordbox[2].playlists = {{"Peak", 0}};
        w.rekordbox[3].playlists = {{"Peak", 1}};
        w.rekordboxPlaylists = {{"Peak", false, 5}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.empty());
        assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].path == "Warmup");
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "Peak");
        World after = w;
        apply(after, p);
        assert(!hasPlaylist(after, "Warmup") && engineOrder(after, "Peak") == (Deps{"music/c.mp3", "music/d.mp3"}));
        assert(plan(after, recordAfterSave(base, w, p)).empty());
        std::cout << "a rename that also replaced every track reads as delete and create, the accepted reading (#99) "
                     "OK\n";
    }

    // #99, then #125: Engine's "T73 Delete Me" changed since the record
    // (E put in on the player), so its delete is not plain. The members
    // share nothing, but both readings would keep E and so write the same:
    // no question, one rename row, ticked as any rename, with rekordbox's
    // changes as member rows and E Engine's own. Saved, the record and
    // Engine agree.
    {
        const auto [w, base] = issueWorld(true, 1);
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && "both readings write the same: nothing to ask");
        assert(p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "T73 Delete Me"
               && p.playlistsToRename[0].toPath == "T73 New" && p.playlistsToRename[0].header.checkedByDefault);
        std::cout << "  #125 (E): " << p.playlistsToRename[0].header.reasonText << "\n";
        World after = w;
        apply(after, p);
        assert(!hasPlaylist(after, "T73 Delete Me"));
        assert(engineOrder(after, "T73 New") == (Deps{"music/c.mp3", "music/d.mp3", "music/e.mp3"}));
        const auto record = recordAfterSave(base, w, p);
        assert(recorded(record, 2) && recorded(record, 2)->members == (Deps{"music/c.mp3", "music/d.mp3"}));
        const auto next = plan(after, record);
        assert(next.conflicts.empty() && next.membership.empty() && next.playlistsToCreate.empty()
               && next.playlistsToRename.empty() && next.playlistsToDelete.empty());
        assert(next.engineOwnKept.size() == 1 && next.engineOwnKept[0].header.key == "member:2:music/e.mp3"
               && "E is Engine DJ's own, nothing to write");
        std::cout << "a reused id whose old playlist Engine DJ changed: no question, one rename that keeps E (#125) OK\n";
    }

    // #99: the old path is two playlists in Engine: as before, a refusal
    // under the id and nothing created; the record keeps the old playlist.
    {
        const auto [w, base] = issueWorld(false, 2);
        const auto p = plan(w, base);
        assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.playlistsToRename.empty());
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:2");
        assert(p.conflicts[0].header.reason == EngineUpdateReason::EnginePathAmbiguous);
        const auto record = recordAfterSave(base, w, p);
        assert(recorded(record, 2) && recorded(record, 2)->path == "T73 Delete Me");
        std::cout << "a reused id at an ambiguous old path: as before, refused and kept (#99) OK\n";
    }

    // #99: folder F renamed to G, its playlist X empty in the record and in
    // rekordbox: X moves with its folder and needs nothing.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        w.rekordboxPlaylists = {{"F", true, 3}, {"F/X", false, 4}};
        w.enginePlaylists = {{"F", true, 1}, {"F/X", false, 1}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"G", true, 3}, {"G/X", false, 4}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "F"
               && p.playlistsToRename[0].toPath == "G");
        assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.membership.empty());
        World after = w;
        apply(after, p);
        assert(hasPlaylist(after, "G/X") && !hasPlaylist(after, "F/X"));
        assert(plan(after, recordAfterSave(base, w, p)).empty());
        std::cout << "a folder renamed with an empty playlist in it: only the folder's rename (#99) OK\n";
    }

    // #112: rekordbox renamed folder F to G and deleted F/X. The delete
    // does not need the rename (it ticks apart: no dependsOn), so it says
    // where Engine has X before the save, F/X, besides where it is after
    // every rename of the plan, G/X. With the rename left out, the writer
    // finds X at F/X; with it, at G/X; never at G/X while Engine has F.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"F/X", 0}}), rb("2", "Music/B.mp3", {{"F/Y", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"F/X", 0}}), en("e2", "Music/B.mp3", {{"F/Y", 0}})};
        w.rekordboxPlaylists = {{"F", true, 3}, {"F/X", false, 4}, {"F/Y", false, 5}};
        w.enginePlaylists = {{"F", true, 1}, {"F/X", false, 1}, {"F/Y", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3", {{"G/Y", 0}})};
        w.rekordboxPlaylists = {{"G", true, 3}, {"G/Y", false, 5}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].header.key == "playlist:3"
               && p.playlistsToRename[0].fromPath == "F" && p.playlistsToRename[0].toPath == "G");
        assert(p.playlistsToDelete.size() == 1);
        const PlaylistDelete &del = p.playlistsToDelete[0];
        assert(del.header.key == "playlist:4" && del.header.checkedByDefault && !del.folder);
        assert(del.header.dependsOn.empty() && "the delete does not need the folder's rename");
        assert(del.path == "G/X");
        if (del.pathNow != "F/X") {
            std::cerr << "FAIL: the delete of \"F/X\" names Engine DJ's path before the save as \"" << del.pathNow
                      << "\"\n";
        }
        assert(del.pathNow == "F/X");
        assert(del.movedBy == (std::vector<std::uint32_t>{4, 3}) && "the delete is moved by itself and folder F");
        const std::vector<RenameStep> rename{{3, "F", "G"}};
        assert(pathAfterRenames(del.pathNow, {}, del.movedBy) == "F/X");
        assert(pathAfterRenames(del.pathNow, rename, del.movedBy) == "G/X");
        assert(pathAfterRenames("FX", rename, {3}) == "FX" && pathAfterRenames("F", rename, {3}) == "G");
        // #324: a top-level "F/X" (id 9) is not inside folder F, so F's rename leaves it.
        assert(pathAfterRenames("F/X", rename, {9}) == "F/X");
        std::cout << "a delete under a renamed folder names Engine DJ's path before the save (#112) OK\n";
    }

    // #324: rekordbox deleted the empty folder A; the top-level playlist
    // "A/B" beside it is not inside it, so the delete takes nothing along
    // and is no refusal.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/B", false, 1, {"A/B"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        const auto p = plan(w, base);
        for (const auto &conflict : p.conflicts) {
            std::cerr << "FAIL: deleting folder A is refused: " << conflict.header.reasonText << "\n";
        }
        assert(p.conflicts.empty());
        assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].pdbId == 1
               && p.playlistsToDelete[0].pathNow == "A");
        std::cout << "deleting folder A leaves a top-level \"A/B\" alone (#324) OK\n";
    }
    // #324: a top-level playlist titled "A/B" is not inside folder A. When
    // rekordbox renames A to X and that playlist to "A/B2" in one sync,
    // Engine still has the playlist at "A/B": A's rename does not move it.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}},
                                {"A/C", false, 3, 1, "C", 0, {"A", "C"}},
                                {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/C", false, 1, {"A", "C"}}, {"A/B", false, 1, {"A/B"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"X", true, 1, 0, "X", 0, {"X"}},
                                {"X/C", false, 3, 1, "C", 0, {"X", "C"}},
                                {"A/B2", false, 2, 0, "A/B2", 1, {"A/B2"}}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 2);
        for (const auto &rename : p.playlistsToRename) {
            if (rename.pdbId == 2 && rename.fromPath != "A/B") {
                std::cerr << "FAIL: the rename of top-level \"A/B\" starts at \"" << rename.fromPath << "\"\n";
            }
            assert(rename.pdbId != 2 || (rename.fromPath == "A/B" && rename.toPath == "A/B2"));
            assert(rename.pdbId != 1 || (rename.fromPath == "A" && rename.toPath == "X"));
        }
        std::cout << "folder A's rename leaves a top-level \"A/B\" where it is (#324) OK\n";
    }
    // #324: rekordbox gave folder A's id to a new playlist Q. Engine's
    // top-level playlist "A/B" is not inside folder A, so it does not stand
    // in the way: A is deleted, Q created, and "A/B" left alone.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/B", false, 1, {"A/B"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"Q", false, 1, 0, "Q", 0, {"Q"}}, {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        const auto p = plan(w, base);
        for (const auto &conflict : p.conflicts) {
            std::cerr << "FAIL: folder A given to Q is refused: " << conflict.header.reasonText << "\n";
        }
        assert(p.conflicts.empty());
        assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].pdbId == 1
               && p.playlistsToDelete[0].pathNow == "A" && p.playlistsToDelete[0].folder);
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "Q");
        assert(p.playlistsToRename.empty() && p.membership.empty());
        // (The harness's apply() goes by path and would take "A/B" with A;
        // Engine deletes by row.)
        std::cout << "folder A given to a new playlist Q leaves a top-level \"A/B\" alone (#324) OK\n";
    }
    // #324: as above, with C inside folder A deleted in rekordbox and still
    // in Engine. What keeps A is rekordbox's own delete of C, offered here;
    // the top-level "A/B" beside A is not inside it and changes nothing.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}},
                                {"A/C", false, 3, 1, "C", 0, {"A", "C"}},
                                {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/C", false, 1, {"A", "C"}}, {"A/B", false, 1, {"A/B"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"Q", false, 1, 0, "Q", 0, {"Q"}}, {"A/B", false, 2, 0, "A/B", 1, {"A/B"}}};
        const auto p = plan(w, base);
        const EngineUpdateConflict *refused = nullptr;
        for (const auto &conflict : p.conflicts) {
            if (conflict.header.key == "playlist:1") {
                refused = &conflict;
            }
        }
        assert(refused);
        if (refused->header.reasonText.find("still holds what rekordbox moved out of it or deleted from it")
            == std::string::npos) {
            std::cerr << "FAIL: folder A given to Q is refused for the wrong reason: " << refused->header.reasonText
                      << "\n";
        }
        assert(refused->header.reasonText.find("still holds what rekordbox moved out of it or deleted from it")
               != std::string::npos);
        std::cout << "folder A given to Q waits on C's delete only, not on a top-level \"A/B\" (#324) OK\n";
    }
    // #324: rekordbox moves C out of folder A to the top level as "A/C2"
    // and gives A's id to a new playlist Q. "A/C2" spells a path below "A"
    // but is not inside A, so A waits on C's move only, which is offered
    // here: the refusal says so, not that Engine's A changed.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/C", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/C", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/C", false, 3, 1, "C", 0, {"A", "C"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/C", false, 1, {"A", "C"}}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/C2", 0}})};
        w.rekordboxPlaylists = {{"Q", false, 1, 0, "Q", 0, {"Q"}}, {"A/C2", false, 3, 0, "A/C2", 1, {"A/C2"}}};
        const auto p = plan(w, base);
        const EngineUpdateConflict *refused = nullptr;
        for (const auto &c : p.conflicts) {
            if (c.header.key == "playlist:1") {
                refused = &c;
            } else {
                std::cerr << "FAIL: " << c.header.key << ": " << c.header.reasonText << "\n";
            }
        }
        assert(refused && p.conflicts.size() == 1);
        if (refused->header.reasonText.find("still holds what rekordbox moved out of it or deleted from it")
            == std::string::npos) {
            std::cerr << "FAIL: folder A given to Q is refused for the wrong reason: " << refused->header.reasonText
                      << "\n";
        }
        assert(refused->header.reasonText.find("still holds what rekordbox moved out of it or deleted from it")
               != std::string::npos);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].pdbId == 3
               && p.playlistsToRename[0].fromPath == "A/C" && p.playlistsToRename[0].toPath == "A/C2"
               && p.playlistsToRename[0].toTitles == std::vector<std::string>{"A/C2"});
        std::cout << "folder A given to Q waits on C's move to a top-level \"A/C2\" (#324) OK\n";
    }
    // #324: as above, but C's new top-level title is "A/C", the very path
    // it had inside A. Engine cannot tell the two places apart by the path
    // its rename goes by, so the move is refused with what to do, and A,
    // which still holds C, waits with it rather than take C along.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/C", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/C", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/C", false, 3, 1, "C", 0, {"A", "C"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/C", false, 1, {"A", "C"}}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"A/C", false, 3, 0, "A/C", 1, {"A/C"}}};
        const auto p = plan(w, base);
        std::set<std::string> refused;
        for (const auto &c : p.conflicts) {
            refused.insert(c.header.key);
            std::cerr << "  " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        for (const auto &r : p.playlistsToRename) {
            std::cerr << "FAIL: a rename of id " << r.pdbId << " from \"" << r.fromPath << "\" to \"" << r.toPath
                      << "\"\n";
        }
        for (const auto &d : p.playlistsToDelete) {
            std::cerr << "FAIL: a delete of \"" << d.path << "\", which still holds C\n";
        }
        assert(refused == std::set<std::string>({"playlist:1", "playlist:3"}));
        assert(p.playlistsToRename.empty() && p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
        assert(p.membership.empty());
        std::cout << "C moved out of A to a top-level \"A/C\" is refused, and A waits with it (#324) OK\n";
    }
    // #324: folder A holds B, which holds a track. rekordbox renames A to
    // X and makes a new, empty top-level playlist titled "A/B". Engine's
    // "A/B" is B inside A, which moves with A: the new one is created, B
    // needs no rename of its own, and nothing is in conflict.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/B", false, 3, 1, "B", 0, {"A", "B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/B", false, 1, {"A", "B"}}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"X/B", 0}})};
        w.rekordboxPlaylists = {{"X", true, 1, 0, "X", 0, {"X"}},
                                {"X/B", false, 3, 1, "B", 0, {"X", "B"}},
                                {"A/B", false, 9, 0, "A/B", 1, {"A/B"}}};
        const auto p = plan(w, base);
        for (const auto &r : p.playlistsToRename) {
            if (r.pdbId != 1) {
                std::cerr << "FAIL: a rename of id " << r.pdbId << " from \"" << r.fromPath << "\" to \"" << r.toPath
                          << "\"\n";
            }
        }
        for (const auto &c : p.conflicts) {
            std::cerr << "FAIL: " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        if (p.playlistsToCreate.empty()) {
            std::cerr << "FAIL: the new top-level \"A/B\" is not created\n";
        }
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].pdbId == 1
               && p.playlistsToRename[0].fromPath == "A" && p.playlistsToRename[0].toPath == "X");
        assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].pdbId == 9
               && p.playlistsToCreate[0].path == "A/B" && !p.playlistsToCreate[0].folder
               && p.playlistsToCreate[0].titles == std::vector<std::string>{"A/B"});
        // Created once A's rename has moved Engine's "A/B" away: the page
        // stages that rename first, and unticking it takes the create along.
        const auto &needs = p.playlistsToCreate[0].header.dependsOn;
        assert(std::find(needs.begin(), needs.end(), "playlist:1") != needs.end());
        assert(p.conflicts.empty() && p.membership.empty() && p.playlistsToDelete.empty());
        std::cout << "a new top-level \"A/B\" beside folder A renamed to X is created (#324) OK\n";
    }

    // #455: a new one at the name rekordbox took from another. It is made
    // once that one has its new name in Engine, never put into it.
    {
        const auto say = [](const EngineUpdateProposal &p) {
            for (const auto &r : p.playlistsToRename) {
                std::cerr << "  rename \"" << r.fromPath << "\" to \"" << r.toPath << "\"\n";
            }
            for (const auto &c : p.playlistsToCreate) {
                std::cerr << "  create \"" << c.path << "\"\n";
            }
            for (const auto &d : p.playlistsToDelete) {
                std::cerr << "  delete \"" << d.path << "\"\n";
            }
            for (const auto &m : p.membership) {
                std::cerr << "  " << m.header.key << " in \"" << m.playlistPath << "\"\n";
            }
            for (const auto &c : p.conflicts) {
                std::cerr << "  " << c.header.key << ": " << c.header.reasonText << "\n";
            }
        };
        const auto needs = [](const seabass::domain::EngineUpdateItemHeader &header, const std::string &key) {
            return std::find(header.dependsOn.begin(), header.dependsOn.end(), key) != header.dependsOn.end();
        };
        // Tracks A and B, each in the playlist named for it, in both.
        const auto world = [](const std::string &a, std::uint32_t aId, const std::string &b, std::uint32_t bId) {
            World w;
            w.rekordbox = {rb("1", "Music/A.mp3", {{a, 0, aId}}), rb("2", "Music/B.mp3", {})};
            w.engine = {en("e1", "Music/A.mp3", {{a, 0}}), en("e2", "Music/B.mp3", {})};
            if (!b.empty()) {
                w.rekordbox[1].playlists = {{b, 0, bId}};
                w.engine[1].playlists = {{b, 0}};
            }
            w.importKey = {{"e1", 14204}, {"e2", 14204}};
            return w;
        };
        // Folder X becomes New; a new X with "Set", with a playlist of the
        // name the old one's has, or with nothing in it.
        // With a record as Seabass saved it before, the new X in it too.
        for (const bool recorded : {false, true}) {
            for (const std::string inside : {"Set", "In", "Engine's", ""}) {
                World w = world("X/In", 11, "", 0);
                w.rekordboxPlaylists = {{"X", true, 10, 0, "X"}, {"X/In", false, 11, 10, "In"}};
                w.enginePlaylists = {{"X", true, 1}, {"X/In", false, 1}};
                auto base = baselineOf(w);
                if (recorded) {
                    auto x = base.playlists.front();
                    x.id = 30;
                    base.playlists.insert(inside == "In" ? base.playlists.begin() : base.playlists.end(), x);
                }
                if (inside == "Engine's") {
                    w.enginePlaylists.push_back({"X/" + inside, false, 1});  // made there since
                }
                w.rekordboxPlaylists = {{"New", true, 10, 0, "New"}, {"New/In", false, 11, 10, "In"}, {"X", true, 30, 0, "X", 1}};
                w.rekordbox[0].playlists = {{"New/In", 0, 11}};
                if (!inside.empty()) {
                    w.rekordboxPlaylists.push_back({"X/" + inside, false, 31, 30, inside});
                    w.rekordbox[1].playlists = {{"X/" + inside, 0, 31}};
                }
                const auto p = plan(w, base);
                say(p);
                assert(p.conflicts.empty() && p.playlistsToDelete.empty());
                assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].toPath == "New");
                assert(p.playlistsToCreate.size() == (inside.empty() ? 1u : 2u) && p.playlistsToCreate[0].path == "X"
                       && p.playlistsToCreate[0].folder);
                for (const auto &c : p.playlistsToCreate) {
                    assert(c.header.checkedByDefault && needs(c.header, "playlist:10"));
                }
                assert(p.membership.size() == (inside.empty() ? 0u : 1u));
                apply(w, p);
                const auto again = plan(w, baselineOf(w));
                say(again);
                assert(again.conflicts.empty() && again.playlistsToCreate.empty() && again.playlistsToRename.empty()
                       && again.playlistsToDelete.empty() && again.membership.empty());
            }
        }
        // Engine's own Set in the old X, recorded as the new X's (as Seabass
        // did before), and one of the old X's that rekordbox has in the new.
        for (const bool back : {false, true}) {
            World w = world("X/In", 11, "X/Set", 31);
            w.rekordboxPlaylists = {{"X", true, 10, 0, "X"}, {"X/In", false, 11, 10, "In"}, {"X/Set", false, 31, 10, "Set"}};
            w.enginePlaylists = {{"X", true, 1}, {"X/In", false, 1}, {"X/Set", false, 1}};
            auto base = baselineOf(w);
            if (!back) {
                auto x = base.playlists.front();
                x.id = 30;
                base.playlists.push_back(x);
                for (auto &one : base.playlists) {
                    if (one.id == 31) {
                        one.parentId = 30;
                    }
                }
            }
            w.rekordboxPlaylists = {{"New", true, 10, 0, "New"}, {"New/In", false, 11, 10, "In"},
                                    {"X", true, 30, 0, "X", 1}, {"X/Set", false, 31, 30, "Set"}};
            w.rekordbox[0].playlists = {{"New/In", 0, 11}};
            const auto p = plan(w, base);
            say(p);
            assert(p.conflicts.empty() && p.engineOwnKept.size() == (back ? 0u : 1u) && p.playlistsToDelete.empty());
            assert(p.playlistsToRename.size() == (back ? 2u : 1u) && p.playlistsToCreate.size() == (back ? 1u : 2u));
            assert(p.membership.size() == (back ? 0u : 1u));
            if (back) {
                const auto &out = p.playlistsToRename.back();
                assert(out.fromPath == "New/Set" && out.toPath == "X/Set" && needs(out.header, "playlist:30"));
                assert(p.playlistsToRename.front().turn < out.turn);
                assert(out.header.reasonText
                       == "rekordbox has this playlist in the new \"X\" now; Engine DJ's goes there from \"New\"");
            }
            apply(w, p);
            const auto again = plan(w, baselineOf(w));
            say(again);
            assert(again.conflicts.empty() && again.playlistsToCreate.empty() && again.playlistsToRename.empty()
                   && again.membership.empty());
        }
        // The id under the new X's Set is another one's: a folder's before,
        // or its tracks do not say it is the same playlist (#124, #125).
        for (const bool kind : {true, false}) {
            World w = world("X/In", 11, kind ? "" : "X/Set", 31);
            w.rekordbox.push_back(rb("3", "Music/C.mp3"));
            w.engine.push_back(en("e3", "Music/C.mp3"));
            w.rekordboxPlaylists = {{"X", true, 10, 0, "X"}, {"X/In", false, 11, 10, "In"}, {"X/Set", kind, 31, 10, "Set"}};
            w.enginePlaylists = {{"X", true, 1}, {"X/In", false, 1}, {"X/Set", kind, 1}};
            const auto base = baselineOf(w);
            w.rekordboxPlaylists = {{"New", true, 10, 0, "New"}, {"New/In", false, 11, 10, "In"},
                                    {"X", true, 30, 0, "X", 1}, {"X/Set", false, 31, 30, "Set"}};
            w.rekordbox[0].playlists = {{"New/In", 0, 11}};
            w.rekordbox[1].playlists.clear();
            w.rekordbox[2].playlists = {{"X/Set", 0, 31}};
            const auto p = plan(w, base);
            say(p);
            assert(p.playlistsToRename.size() == 1 && p.playlistsToRename.front().toPath == "New");
            if (kind) {
                // The old folder goes along to New and stays there.
                assert(p.conflicts.empty() && p.playlistsToCreate.size() == 2 && p.playlistsToDelete.empty());
            } else {
                assert(p.conflicts.size() == 1 && p.playlistsToDelete.empty() && p.playlistsToCreate.size() == 1);
                assert(p.conflicts[0].header.reasonText.find("either rekordbox deleted \"New/Set\" and \"X/Set\" is a new")
                       != std::string::npos);
            }
        }
        // The same for a playlist, and for three in a row: P to Q, Q to R.
        for (const bool chain : {false, true}) {
            World w = world("P", 10, chain ? "Q" : "", 20);
            w.rekordboxPlaylists = {{"P", false, 10, 0, "P"}};
            w.enginePlaylists = {{"P", false, 1}};
            if (chain) {
                w.rekordboxPlaylists.push_back({"Q", false, 20, 0, "Q"});
                w.enginePlaylists.push_back({"Q", false, 1});
            }
            const auto base = baselineOf(w);
            w.rekordbox.push_back(rb("3", "Music/C.mp3", {{"P", 0, 30}}));
            w.engine.push_back(en("e3", "Music/C.mp3", {}));
            w.rekordboxPlaylists = {{"P", false, 30, 0, "P"}, {"Q", false, 10, 0, "Q"}};
            w.rekordbox[0].playlists = {{"Q", 0, 10}};
            if (chain) {
                w.rekordboxPlaylists.push_back({"R", false, 20, 0, "R"});
                w.rekordbox[1].playlists = {{"R", 0, 20}};
            }
            const auto p = plan(w, base);
            say(p);
            assert(p.conflicts.empty() && p.playlistsToDelete.empty());
            assert(p.playlistsToRename.size() == (chain ? 2u : 1u));
            assert(p.playlistsToRename.back().fromPath == "P" && p.playlistsToRename.back().toPath == "Q");
            assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "P"
                   && needs(p.playlistsToCreate[0].header, "playlist:10"));
            assert(p.membership.size() == 1 && p.membership[0].playlistPath == "P");
            apply(w, p);
            const auto again = plan(w, baselineOf(w));
            say(again);
            assert(again.conflicts.empty() && again.playlistsToCreate.empty() && again.membership.empty());
        }
        // Two that swapped names: asked, nothing written into either.
        for (const std::string other : {"", "In", "Other"}) {
            const bool folders = !other.empty();
            const std::string in = folders ? "/In" : "";
            const std::string its = folders ? "/" + other : "";
            World w = world("P" + in, 11, "Q" + its, 21);
            const auto lists = [&](const std::string &a, const std::string &b) {
                std::vector<PlaylistInfo> all;
                if (folders) {
                    all = {{a, true, 10, 0, a}, {a + in, false, 11, 10, "In"}, {b, true, 20, 0, b}, {b + its, false, 21, 20, other}};
                } else {
                    all = {{a, false, 11, 0, a}, {b, false, 21, 0, b}};
                }
                return all;
            };
            w.rekordboxPlaylists = lists("P", "Q");
            w.enginePlaylists = folders ? std::vector<EnginePlaylistInfo>{{"P", true, 1}, {"P/In", false, 1}, {"Q", true, 1}, {"Q" + its, false, 1}}
                                        : std::vector<EnginePlaylistInfo>{{"P", false, 1}, {"Q", false, 1}};
            w.enginePlaylists = seabass::testing::titled(w.enginePlaylists);
            const auto base = baselineOf(w);
            w.rekordboxPlaylists = lists("Q", "P");
            w.rekordbox[0].playlists = {{"Q" + in, 0, 11}};
            w.rekordbox[1].playlists = {{"P" + its, 0, 21}};
            const auto p = plan(w, base);
            say(p);
            assert(p.membership.empty() && p.playlistsToCreate.empty() && p.playlistsToRename.empty()
                   && p.playlistsToDelete.empty());
            // A folder refused: what is inside it is as well.
            assert(p.conflicts.size() == (other == "Other" ? 4u : 2u));
            for (const auto &c : p.conflicts) {
                assert(!c.header.checkedByDefault && c.rekordboxChoice.empty() && c.engineChoice.empty());
                // Browse renames in every library at once.
                assert(c.header.reasonText.find("Browse") == std::string::npos);
            }
            // Only the ids went round, the tracks stayed: nothing to ask.
            // And each with a new one named as the other's, so that neither
            // folder holds more of Engine's: they stay, what is inside moves.
            if (other == "Other") {
                w.rekordboxPlaylists.push_back({"P/In", false, 31, 20, "In", 1});
                w.rekordboxPlaylists.push_back({"Q/Other", false, 32, 10, "Other", 1});
                w.rekordbox.push_back(rb("3", "Music/C.mp3", {{"P/In", 0, 31}}));
                w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"Q/Other", 0, 32}}));
                w.engine.push_back(en("e3", "Music/C.mp3", {}));
                w.engine.push_back(en("e4", "Music/D.mp3", {}));
                const auto both = plan(w, base);
                say(both);
                assert(both.conflicts.empty() && both.playlistsToRename.size() == 2 && both.playlistsToCreate.size() == 2);
                apply(w, both);
                for (const auto &t : w.engine) {
                    std::cerr << "  in Engine: " << t.filePath << " in " << t.playlists.at(0).name << "\n";
                    assert(t.playlists.size() == 1 && t.playlists[0].name == byKey(w.rekordbox, keyOf(t))->playlists[0].name);
                }
                continue;
            }
            w.rekordbox[0].playlists = {{"P" + in, 0, 21}};
            w.rekordbox[1].playlists = {{"Q" + in, 0, 11}};
            const auto ids = plan(w, base);
            say(ids);
            assert(ids.conflicts.empty() && ids.membership.empty() && ids.playlistsToCreate.empty()
                   && ids.playlistsToRename.empty() && ids.playlistsToDelete.empty());
        }
        // Swapped, and one of them holds all of the other's as well: asked
        // on both sides. Once Engine has the names, nothing is left to ask.
        {
            World w;
            w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 10}, {"Q", 0, 20}}), rb("2", "Music/B.mp3", {{"Q", 1, 20}}),
                           rb("3", "Music/C.mp3", {{"Q", 2, 20}}), rb("4", "Music/D.mp3", {})};
            w.engine = {en("e1", "Music/A.mp3", {{"P", 0}, {"Q", 0}}), en("e2", "Music/B.mp3", {{"Q", 1}}),
                        en("e3", "Music/C.mp3", {{"Q", 2}}), en("e4", "Music/D.mp3", {})};
            w.rekordboxPlaylists = {{"P", false, 10, 0, "P"}, {"Q", false, 20, 0, "Q"}};
            w.enginePlaylists = {{"P", false, 1}, {"Q", false, 1}};
            const auto base = baselineOf(w);
            w.rekordboxPlaylists = {{"Q", false, 10, 0, "Q"}, {"P", false, 20, 0, "P"}};
            const auto swapped = [](std::vector<Track> &tracks) {
                for (auto &t : tracks) {
                    for (auto &m : t.playlists) {
                        m.name = m.name == "P" ? "Q" : "P";
                    }
                }
            };
            swapped(w.rekordbox);
            w.rekordbox[3].playlists = {{"Q", 1, 10}};  // and one more
            const auto p = plan(w, base);
            say(p);
            assert(p.conflicts.size() == 2 && p.membership.empty() && p.playlistsToCreate.empty()
                   && p.playlistsToRename.empty() && p.playlistsToDelete.empty());
            for (const auto &c : p.conflicts) {
                assert(c.header.reasonText.find("give that one another name there first") != std::string::npos);
            }
            swapped(w.engine);
            const auto after = plan(w, base);
            say(after);
            assert(after.conflicts.empty() && after.membership.size() == 1 && after.membership[0].playlistPath == "Q");
        }
        // The other one's row is open, and Engine's holds as much of it as of
        // the new one: that waits.
        for (const bool more : {false, true}) {
            World w;
            w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0, 10}}), rb("2", "Music/B.mp3", {{"P", 1, 10}}),
                           rb("3", "Music/C.mp3", {{"P", 2, 10}})};
            w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                        en("e3", "Music/C.mp3", {{"P", 2}})};
            w.rekordboxPlaylists = {{"P", false, 10, 0, "P"}};
            w.enginePlaylists = {{"P", false, 1}};
            const auto base = baselineOf(w);
            w.rekordboxPlaylists = {{"P", false, 30, 0, "P"}, {"New", false, 10, 0, "New"}};
            w.rekordbox[0].playlists = {{"New", 0, 10}};
            w.rekordbox[1].playlists.clear();
            w.rekordbox[2].playlists = {{"P", 0, 30}};
            if (more) {  // the new one is Engine's, plainly
                w.rekordbox[1].playlists = {{"P", 1, 30}};
            }
            const auto p = plan(w, base);
            say(p);
            const auto row = [&](const std::string &key) {
                return std::count_if(p.conflicts.begin(), p.conflicts.end(), [&](const auto &c) { return c.header.key == key; });
            };
            assert(row("playlist:10") == 1 && row("playlist:30") == (more ? 0 : 1));
            assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && (more || p.membership.empty()));
        }
        // Engine has one of its own at the renamed one's new name.
        {
            World w = world("P", 10, "", 0);
            w.rekordboxPlaylists = {{"P", false, 10, 0, "P"}};
            w.enginePlaylists = {{"P", false, 1}};
            const auto base = baselineOf(w);
            w.enginePlaylists.push_back({"Q", false, 1});
            w.rekordboxPlaylists = {{"P", false, 30, 0, "P"}, {"Q", false, 10, 0, "Q"}};
            w.rekordbox[0].playlists = {{"Q", 0, 10}};
            w.rekordbox[1].playlists = {{"P", 0, 30}};
            const auto p = plan(w, base);
            say(p);
            assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:30");
            assert(p.conflicts[0].header.reasonText.find("give that one another name there first") != std::string::npos);
            for (const auto &m : p.membership) {
                assert(m.playlistPath != "P");
            }
        }
        // Recorded both at P with the same tracks, as Seabass did before.
        {
            World w = world("P", 10, "", 0);
            w.rekordboxPlaylists = {{"P", false, 10, 0, "P"}};
            w.enginePlaylists = {{"P", false, 1}};
            auto base = baselineOf(w);
            base.playlists.push_back(base.playlists.front());
            base.playlists.back().id = 30;
            w.rekordboxPlaylists = {{"P", false, 30, 0, "P"}, {"Q", false, 10, 0, "Q"}};
            w.rekordbox[0].playlists = {{"Q", 0, 10}, {"P", 0, 30}};
            const auto p = plan(w, base);
            say(p);
            assert(p.conflicts.empty() && p.playlistsToRename.size() == 1 && p.playlistsToCreate.size() == 1);
            assert(p.membership.size() == 1 && p.membership[0].playlistPath == "P"
                   && p.membership[0].kind == MembershipEdit::Kind::Add && p.membership[0].header.checkedByDefault);
        }
        // Two recorded that only read alike, "A/B" and B inside A (#324):
        // Engine's is the first, whatever became of the other.
        {
            World w;
            w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0, 9}, {"A/B", 0, 11}}), rb("2", "Music/B.mp3", {{"A/B", 1, 11}})};
            w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}}), en("e2", "Music/B.mp3", {{"A/B", 1}})};
            w.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/B", false, 11, 1, "B", 0, {"A", "B"}},
                                    {"A/B", false, 9, 0, "A/B", 1, {"A/B"}}};
            w.enginePlaylists = {{"A", true, 1, {"A"}}, {"A/B", false, 1, {"A/B"}}};
            const auto base = baselineOf(w);
            w.rekordboxPlaylists[1] = {"A/C", false, 11, 1, "C", 0, {"A", "C"}};
            w.rekordbox[0].playlists = {{"A/B", 0, 9}, {"A/C", 0, 11}};
            w.rekordbox[1].playlists = {{"A/C", 1, 11}};
            const auto p = plan(w, base);
            say(p);
            for (const auto &c : p.conflicts) {
                assert(c.header.key != "playlist:9");
            }
        }
        std::cout << "a new playlist at a renamed one's name, and two that swapped names (#455) OK\n";
    }

    // Seabass 1.0.0 to 1.0.5 wrote rekordbox's top-level "A/B" to Engine
    // as B inside a folder A. Engine's titles differ from rekordbox's, but
    // rekordbox has and had no playlist B inside A: Engine's is its own.
    // Unchanged it is quiet, and a track added to it syncs, with or
    // without a record (#324).
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}}), rb("2", "Music/B.mp3", {})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}}), en("e2", "Music/B.mp3", {})};
        w.importKey = {{"e1", 14204}, {"e2", 14204}};
        w.rekordboxPlaylists = {{"A/B", false, 3, 0, "A/B", 0, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 0, {"A"}}, {"A/B", false, 1, {"A", "B"}}};
        const auto base = baselineOf(w);
        const auto check = [](const char *what, const EngineUpdateProposal &p, std::size_t members) {
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: " << what << ": " << c.header.key << ": " << c.header.reasonText << "\n";
            }
            if (p.membership.size() != members) {
                std::cerr << "FAIL: " << what << ": " << p.membership.size() << " membership changes, not " << members
                          << "\n";
            }
            assert(p.conflicts.empty() && p.membership.size() == members);
            assert(p.playlistsToCreate.empty() && p.playlistsToRename.empty() && p.playlistsToDelete.empty());
        };
        check("unchanged", plan(w, base), 0);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}}), rb("2", "Music/B.mp3", {{"A/B", 1}})};
        check("a track added to \"A/B\"", plan(w, base), 1);
        check("a track added, no record", plan(w, std::nullopt), 1);
        std::cout << "a top-level \"A/B\" written by 1.0.5 as B inside A still syncs (#324) OK\n";
    }

    // rekordbox deleted its top-level "A/B", and the one playlist Engine
    // has at that path is B inside a folder A (#324): never deleted for it
    // without being asked, the same tracks in it or not.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A/B", false, 3, 0, "A/B", 0, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 0, {"A"}}, {"A/B", false, 1, {"A", "B"}, 12}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {})};
        w.rekordboxPlaylists.clear();
        const auto p = plan(w, base);
        if (!p.playlistsToDelete.empty()) {
            std::cerr << "FAIL: Engine's B inside A deleted for rekordbox's top-level \"A/B\"\n";
        }
        assert(p.playlistsToDelete.empty() && p.conflicts.size() == 1);
        assert(!p.conflicts[0].engineSide.empty() && p.conflicts[0].rekordboxChoice.size() == 1);
        // Engine's own "A/B" at the top level: deleted as ever.
        w.enginePlaylists = {{"A/B", false, 1, {"A/B"}, 12}};
        const auto own = plan(w, base);
        assert(own.conflicts.empty() && own.playlistsToDelete.size() == 1 && own.playlistsToDelete[0].engineId == 12);
        std::cout << "a deleted \"A/B\" does not take Engine's B inside A along unasked (#324) OK\n";
    }
    // rekordbox had both and deleted both; Engine has B inside A alone:
    // one delete, under that one's key.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordboxPlaylists = {{"A/B", false, 3, 0, "A/B", 0, {"A/B"}},
                                {"A", true, 4, 0, "A", 1, {"A"}},
                                {"A/B", false, 5, 4, "B", 0, {"A", "B"}}};
        w.rekordbox[0].playlists[0].playlistId = 5;
        w.enginePlaylists = {{"A", true, 1, {"A"}, 11}, {"A/B", false, 1, {"A", "B"}, 12}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {})};
        w.rekordboxPlaylists = {{"A", true, 4, 0, "A", 1, {"A"}}};
        const auto p = plan(w, base);
        for (const auto &c : p.conflicts) {
            std::cerr << "FAIL: " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        if (p.playlistsToDelete.size() != 1) {
            std::cerr << "FAIL: " << p.playlistsToDelete.size() << " deletes, not 1\n";
        }
        assert(p.conflicts.empty() && p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].pdbId == 5);
        std::cout << "two deleted items of one spelling, one in Engine: deleted once, as its own (#324) OK\n";
    }

    // rekordbox renamed its top-level "A/B", which the DJ deleted on the
    // player: Engine's B inside A, recorded as its own, is not renamed
    // for it. Asked as for any playlist Engine lost.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}})};
        w.importKey = {{"e1", 14204}};
        w.rekordbox[0].playlists[0].playlistId = 5;
        w.rekordboxPlaylists = {{"A/B", false, 3, 0, "A/B", 0, {"A/B"}},
                                {"A", true, 4, 0, "A", 1, {"A"}},
                                {"A/B", false, 5, 4, "B", 0, {"A", "B"}}};
        w.enginePlaylists = {{"A", true, 1, {"A"}, 11}, {"A/B", false, 1, {"A", "B"}, 12}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists[0] = {"C", false, 3, 0, "C", 0, {"C"}};
        const auto p = plan(w, base);
        for (const auto &r : p.playlistsToRename) {
            std::cerr << "FAIL: renames " << r.fromPath << " to " << r.toPath << " for " << r.pdbId << "\n";
        }
        assert(p.playlistsToRename.empty() && p.playlistsToDelete.empty() && p.membership.empty());
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == playlistItemKey(3));
        std::cout << "a renamed \"A/B\" does not rename Engine's B inside A (#324) OK\n";
    }

    // The same without a record of B inside A: the DJ's own, or "A/B" as
    // 1.0.5 wrote it. Renamed only when the DJ says so, and its tracks
    // wait for the answer.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}}), rb("2", "Music/B.mp3", {})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B", 0}}), en("e2", "Music/B.mp3", {})};
        w.importKey = {{"e1", 14204}, {"e2", 14204}};
        w.rekordboxPlaylists = {{"A/B", false, 3, 0, "A/B", 0, {"A/B"}}};
        w.enginePlaylists = {{"A", true, 0, {"A"}, 11}, {"A/B", false, 1, {"A", "B"}, 12}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"C", false, 3, 0, "C", 0, {"C"}}};
        w.rekordbox = {rb("1", "Music/A.mp3", {{"C", 0}}), rb("2", "Music/B.mp3", {{"C", 1}})};
        const auto p = plan(w, base);
        for (const auto &r : p.playlistsToRename) {
            std::cerr << "FAIL: renames " << r.fromPath << " to " << r.toPath << " unasked\n";
        }
        assert(p.playlistsToRename.empty() && p.playlistsToDelete.empty() && p.membership.empty());
        assert(p.conflicts.size() == 1 && !p.conflicts[0].engineSide.empty() && p.conflicts[0].rekordboxChoice.size() == 1);
        const auto *rename = std::get_if<PlaylistRename>(&p.conflicts[0].rekordboxChoice[0]);
        assert(rename && rename->fromPath == "A/B" && rename->toPath == "C" && rename->engineId == 12);
        // Engine's own "A/B": renamed as ever, the new track with it.
        w.enginePlaylists = {{"A/B", false, 1, {"A/B"}, 12}};
        const auto own = plan(w, base);
        assert(own.conflicts.empty() && own.playlistsToRename.size() == 1 && own.membership.size() == 1);
        assert(own.playlistsToRename[0].engineId == 12 && "the save renames the one read");
        std::cout << "an unrecorded B inside A is renamed for \"A/B\" only when asked (#324) OK\n";
    }

    // The same, one level down: rekordbox's top-level folder "A/B" with C
    // inside it, written by 1.0.5 as A > B > C. A track added to C syncs
    // (#324).
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B/C", 0}}), rb("2", "Music/B.mp3", {})};
        w.engine = {en("e1", "Music/A.mp3", {{"A/B/C", 0}}), en("e2", "Music/B.mp3", {})};
        w.importKey = {{"e1", 14204}, {"e2", 14204}};
        w.rekordboxPlaylists = {{"A/B", true, 3, 0, "A/B", 0, {"A/B"}}, {"A/B/C", false, 4, 3, "C", 0, {"A/B", "C"}}};
        w.enginePlaylists = {{"A", true, 0, {"A"}}, {"A/B", true, 0, {"A", "B"}}, {"A/B/C", false, 1, {"A", "B", "C"}}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"A/B/C", 0}}), rb("2", "Music/B.mp3", {{"A/B/C", 1}})};
        const auto p = plan(w, base);
        for (const auto &c : p.conflicts) {
            std::cerr << "FAIL: " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        assert(p.conflicts.empty() && p.membership.size() == 1);
        assert(p.playlistsToCreate.empty() && p.playlistsToRename.empty() && p.playlistsToDelete.empty());
        std::cout << "C inside a top-level folder \"A/B\" written by 1.0.5 as A > B > C still syncs (#324) OK\n";
    }

    // Two of rekordbox's items spell one path, B inside folder A and a
    // top-level one titled "A/B". Whatever an answer creates goes by the
    // titles of the item it is made for, never by its twin's (#324).
    {
        const auto ownTitles = [](const char *what, const World &w, const EngineUpdateProposal &p) {
            std::vector<PlaylistCreate> creates = p.playlistsToCreate;
            for (const auto &c : p.conflicts) {
                for (const auto &edit : c.rekordboxChoice) {
                    if (const auto *create = std::get_if<PlaylistCreate>(&edit)) {
                        creates.push_back(*create);
                    }
                }
            }
            bool right = true;
            for (const auto &create : creates) {
                for (const auto &info : w.rekordboxPlaylists) {
                    if (info.id == create.pdbId && info.titles != create.titles) {
                        right = false;
                        std::cerr << "FAIL: " << what << ": " << create.path << " of id " << create.pdbId << " is made as";
                        for (const auto &title : create.titles) {
                            std::cerr << " [" << title << "]";
                        }
                        std::cerr << "\n";
                    }
                }
            }
            std::cout << "  " << what << ": " << creates.size() << " created, " << p.conflicts.size() << " conflicts\n";
            return right ? static_cast<int>(creates.size()) : -1;
        };
        // B inside A is recorded and Engine deleted it; "A/B" is new.
        World both;
        both.rekordbox = {rb("1", "Music/A.mp3", {{"A/B", 0}}), rb("2", "Music/B.mp3", {})};
        both.engine = {en("e1", "Music/A.mp3", {}), en("e2", "Music/B.mp3", {})};
        both.importKey = {{"e1", 14204}, {"e2", 14204}};
        both.rekordboxPlaylists = {{"A", true, 1, 0, "A", 0, {"A"}}, {"A/B", false, 2, 1, "B", 0, {"A", "B"}}};
        both.enginePlaylists = {{"A", true, 0, {"A"}}};
        const auto bothBase = baselineOf(both);
        both.rekordboxPlaylists.push_back({"A/B", false, 9, 0, "A/B", 1, {"A/B"}});
        both.rekordbox[1].playlists = {{"A/B", 0, 9}};
        const int shared = ownTitles("a new top-level \"A/B\" beside a deleted B in A", both, plan(both, bothBase));

        // Q moves into a top-level folder "X/Y" that Engine deleted, as it
        // did the folder Y inside X.
        World moved;
        moved.rekordbox = {rb("1", "Music/A.mp3", {{"Q", 0}})};
        moved.engine = {en("e1", "Music/A.mp3", {{"Q", 0}})};
        moved.importKey = {{"e1", 14204}};
        moved.rekordboxPlaylists = {{"X", true, 1, 0, "X", 0, {"X"}},
                                    {"X/Y", true, 2, 1, "Y", 0, {"X", "Y"}},
                                    {"X/Y", true, 5, 0, "X/Y", 1, {"X/Y"}},
                                    {"Q", false, 7, 0, "Q", 2, {"Q"}}};
        moved.enginePlaylists = {{"X", true, 0, {"X"}}, {"Q", false, 1, {"Q"}}};
        const auto movedBase = baselineOf(moved);
        moved.rekordboxPlaylists[3] = {"X/Y/Q", false, 7, 5, "Q", 0, {"X/Y", "Q"}};
        moved.rekordbox[0].playlists = {{"X/Y/Q", 0}};
        const int folder = ownTitles("a move into a top-level folder \"X/Y\"", moved, plan(moved, movedBase));

        // The id of a recorded list now has a top-level "A/B" beside B in
        // A, which shares none of its tracks.
        World reused;
        reused.rekordbox = {rb("1", "Music/A.mp3", {{"X/Y", 0}}), rb("2", "Music/B.mp3", {}), rb("3", "Music/C.mp3", {})};
        reused.engine = {en("e1", "Music/A.mp3", {{"X/Y", 0}}), en("e2", "Music/B.mp3", {}), en("e3", "Music/C.mp3", {})};
        reused.importKey = {{"e1", 14204}, {"e2", 14204}, {"e3", 14204}};
        reused.rekordboxPlaylists = {{"X", true, 6, 0, "X", 0, {"X"}}, {"X/Y", false, 7, 6, "Y", 0, {"X", "Y"}}};
        reused.enginePlaylists = {{"X", true, 0, {"X"}}, {"X/Y", false, 1, {"X", "Y"}}};
        const auto reusedBase = baselineOf(reused);
        reused.rekordboxPlaylists = {{"X", true, 6, 0, "X", 0, {"X"}},
                                     {"A", true, 1, 0, "A", 1, {"A"}},
                                     {"A/B", false, 2, 1, "B", 0, {"A", "B"}},
                                     {"A/B", false, 7, 0, "A/B", 2, {"A/B"}}};
        reused.rekordbox[0].playlists.clear();
        reused.rekordbox[1].playlists = {{"A/B", 0, 2}};
        reused.rekordbox[2].playlists = {{"A/B", 0, 7}};
        const int id = ownTitles("a recorded id given to a top-level \"A/B\" beside B in A", reused, plan(reused, reusedBase));

        // A playlist's id given to the folder Y in X, which Engine deleted,
        // beside a top-level folder "X/Y" that comes first in the list. The
        // one create asked of the DJ where two items share a path: those of
        // playlists are settled before (sharedPath).
        World kind;
        kind.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}})};
        kind.engine = {en("e1", "Music/A.mp3", {{"Old", 0}})};
        kind.importKey = {{"e1", 14204}};
        kind.rekordboxPlaylists = {{"X", true, 1, 0, "X", 0, {"X"}}, {"Old", false, 7, 0, "Old", 1, {"Old"}}};
        kind.enginePlaylists = {{"X", true, 0, {"X"}}, {"Old", false, 1, {"Old"}}};
        const auto kindBase = baselineOf(kind);
        kind.enginePlaylists = {{"Old", false, 1, {"Old"}}};
        kind.rekordboxPlaylists = {{"X/Y", true, 9, 0, "X/Y", 0, {"X/Y"}},
                                   {"X", true, 1, 0, "X", 1, {"X"}},
                                   {"X/Y", true, 7, 1, "Y", 0, {"X", "Y"}}};
        kind.rekordbox[0].playlists.clear();
        const auto kindPlan = plan(kind, kindBase);
        const int given = ownTitles("a playlist's id given to Y in X beside a top-level \"X/Y\"", kind, kindPlan);
        // Y's folder is X, whatever the first item at its path is in.
        const bool inX = kindPlan.conflicts.size() == 1
            && kindPlan.conflicts[0].header.reasonText
                == "rekordbox gave the id of the playlist \"Old\" to the new folder \"X/Y\", so it is no rename; its "
                   "folder \"X\" is not in Engine DJ, so creating it makes the folder too";
        if (!inX) {
            for (const auto &c : kindPlan.conflicts) {
                std::cerr << "FAIL: " << c.header.key << ": " << c.header.reasonText << "\n";
            }
        }

        // The same with both inside a folder that reads "X/Y": Z in Y in X,
        // and Z in a top-level "X/Y".
        World deep = kind;
        deep.rekordboxPlaylists = {{"X", true, 1, 0, "X", 0, {"X"}},
                                   {"X/Y", true, 2, 1, "Y", 0, {"X", "Y"}},
                                   {"Old", false, 7, 0, "Old", 1, {"Old"}}};
        deep.enginePlaylists = {{"X", true, 0, {"X"}}, {"X/Y", true, 0, {"X", "Y"}}, {"Old", false, 1, {"Old"}}};
        deep.rekordbox[0].playlists = {{"Old", 0}};
        const auto deepBase = baselineOf(deep);
        deep.enginePlaylists = {{"Old", false, 1, {"Old"}}};
        deep.rekordbox[0].playlists.clear();
        deep.rekordboxPlaylists = {{"X/Y", true, 8, 0, "X/Y", 0, {"X/Y"}},
                                   {"X/Y/Z", true, 9, 8, "Z", 0, {"X/Y", "Z"}},
                                   {"X", true, 1, 0, "X", 1, {"X"}},
                                   {"X/Y", true, 2, 1, "Y", 0, {"X", "Y"}},
                                   {"X/Y/Z", true, 7, 2, "Z", 0, {"X", "Y", "Z"}}};
        const auto deepPlan = plan(deep, deepBase);
        const int replaced = ownTitles("a playlist's id given to Z in Y in X beside Z in \"X/Y\"", deep, deepPlan);
        for (const auto &c : deepPlan.conflicts) {
            std::cout << "    " << c.header.key << ": " << c.header.reasonText << "\n";
        }
        if (shared < 1 || folder < 1 || id < 1 || given < 1 || !inX || replaced < 1) {
            std::cerr << "FAIL: created by the titles of their own: " << shared << " " << folder << " " << id << " "
                      << given << " " << replaced << "\n";
            std::abort();
        }
        std::cout << "a playlist or folder with a twin at its path is created by its own titles (#324) OK\n";
    }

    // #137: rekordbox moved F/Y out to H/Y and deleted folder F. Engine's
    // delete of F takes everything below it, so it depends on Y's move:
    // unticking the move takes the folder's delete with it, and a record
    // that declines the move keeps the delete out too.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"F/Y", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"F/Y", 0}})};
        w.rekordboxPlaylists = {{"F", true, 3}, {"F/Y", false, 4}, {"H", true, 5}};
        w.enginePlaylists = {{"F", true, 1}, {"F/Y", false, 1}, {"H", true, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"H/Y", 0}})};
        w.rekordboxPlaylists = {{"H", true, 5}, {"H/Y", false, 4}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].header.key == "playlist:4"
               && p.playlistsToRename[0].fromPath == "F/Y" && p.playlistsToRename[0].toPath == "H/Y");
        assert(p.playlistsToDelete.size() == 1);
        const PlaylistDelete &del = p.playlistsToDelete[0];
        assert(del.header.key == "playlist:3" && del.folder && del.path == "F");
        const auto &deps = del.header.dependsOn;
        if (std::find(deps.begin(), deps.end(), "playlist:4") == deps.end()) {
            std::cerr << "FAIL: the delete of folder \"F\" does not depend on the move of \"F/Y\" out of it\n";
        }
        assert(std::find(deps.begin(), deps.end(), "playlist:4") != deps.end());
        World after = w;
        apply(after, p);
        assert(hasPlaylist(after, "H/Y") && !hasPlaylist(after, "F"));

        // The move declined: the folder's delete stays out with it, shown
        // as a row held back that names the move it waits on (a refusal:
        // no buttons), and the record keeps the folder.
        RekordboxBaseline declinedMove = base;
        declinedMove.declined["playlist:4"] = p.playlistsToRename[0].header.rekordboxState;
        const auto q = plan(w, declinedMove);
        assert(q.playlistsToRename.empty() && q.playlistsToDelete.empty());
        const EngineUpdateConflict *held = nullptr;
        for (const auto &c : q.conflicts) {
            if (c.header.key == "playlist:3") {
                held = &c;
            }
        }
        if (!held) {
            std::cerr << "FAIL: the folder's delete held by a declined move is not shown\n";
        }
        assert(held && held->rekordboxChoice.empty() && held->engineChoice.empty());
        assert(held->header.reasonText.find("\"F/Y\"") != std::string::npos);
        assert(std::find(q.declinedSuppressed.begin(), q.declinedSuppressed.end(), "playlist:3")
               == q.declinedSuppressed.end());
        std::cout << "a folder's delete depends on the moves out of it (#137) OK\n";
    }

    // #137, review: rekordbox moved folder F/S to H, where it also made
    // another folder H. The two folders are one in Engine (the paired one,
    // the new H, is created), so no row moves S: F's delete would take S
    // along. A refusal that names it, never a delete depending on H's
    // create.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3")};
        w.rekordboxPlaylists = {{"F", true, 3}, {"F/S", true, 9}};
        w.enginePlaylists = {{"F", true, 1}, {"F/S", true, 1}};
        const auto base = baselineOf(w);
        w.rekordboxPlaylists = {{"H", true, 5}, {"H", true, 9}};
        const auto p = plan(w, base);
        for (const auto &d : p.playlistsToDelete) {
            if (d.path == "F") {
                std::cerr << "FAIL: folder \"F\" is deleted though no row moves \"F/S\" out of it\n";
            }
            assert(d.path != "F");
        }
        bool refused = false;
        for (const auto &c : p.conflicts) {
            if (c.header.key == "playlist:3" && c.rekordboxChoice.empty() && c.engineChoice.empty()
                && c.header.reasonText.find("\"F/S\"") != std::string::npos) {
                refused = true;
            }
        }
        assert(refused);
        std::cout << "a folder's delete with an item no row moves out is refused (#137) OK\n";
    }

    // #137, review: nested. rekordbox moved F/S/Y out to the top and
    // deleted F/S and F. F/S's delete depends on Y's move; F's on both.
    // Y's move declined: both deletes held, each naming what it waits on.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"F/S/Y", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"F/S/Y", 0}})};
        w.rekordboxPlaylists = {{"F", true, 3}, {"F/S", true, 4}, {"F/S/Y", false, 5}};
        w.enginePlaylists = {{"F", true, 1}, {"F/S", true, 1}, {"F/S/Y", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Y", 0}})};
        w.rekordboxPlaylists = {{"Y", false, 5}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "F/S/Y"
               && p.playlistsToRename[0].toPath == "Y");
        assert(p.playlistsToDelete.size() == 2 && p.playlistsToDelete[0].path == "F/S"
               && p.playlistsToDelete[1].path == "F");
        const auto has = [](const PlaylistDelete &d, const std::string &key) {
            return std::find(d.header.dependsOn.begin(), d.header.dependsOn.end(), key) != d.header.dependsOn.end();
        };
        assert(has(p.playlistsToDelete[0], "playlist:5"));
        assert(has(p.playlistsToDelete[1], "playlist:5") && has(p.playlistsToDelete[1], "playlist:4"));
        World after = w;
        apply(after, p);
        assert(hasPlaylist(after, "Y") && !hasPlaylist(after, "F") && !hasPlaylist(after, "F/S"));

        RekordboxBaseline declinedMove = base;
        declinedMove.declined["playlist:5"] = p.playlistsToRename[0].header.rekordboxState;
        const auto q = plan(w, declinedMove);
        assert(q.playlistsToRename.empty() && q.playlistsToDelete.empty());
        int held = 0;
        for (const auto &c : q.conflicts) {
            if ((c.header.key == "playlist:3" || c.header.key == "playlist:4")
                && c.header.reasonText.find("\"F/S/Y\"") != std::string::npos) {
                ++held;
            }
        }
        assert(held == 2);
        std::cout << "nested folder deletes depend on the move out of them (#137) OK\n";
    }

    // #99, then #125: a recorded list and rekordbox's under its id that
    // share tracks, or one with no tracks. A rename by id where rekordbox's
    // keeps at least half of the recorded tracks, or the recorded list is
    // empty (a rename then takes nothing out of Engine). Where it keeps
    // fewer (the House/Warmup case, a small new list borrowing from a big
    // deleted one, or rekordbox's list empty), the members do not say it
    // is the same playlist: a conflict under the id, and either answer
    // leaves Engine with rekordbox's list.
    {
        struct Case
        {
            const char *what;
            std::vector<std::string> before;
            std::vector<std::string> now;
            bool unsure;
        };
        const std::vector<Case> cases = {
            {"one of five kept", {"A", "B", "C", "D", "E"}, {"A", "F", "G"}, true},
            {"two of four kept", {"A", "B", "C", "D"}, {"A", "B", "E"}, false},
            {"the recorded list empty", {}, {"A", "B"}, false},
            {"rekordbox's list empty", {"A", "B"}, {}, true},
            {"House and Warmup", {"A", "B", "C", "D", "E", "F", "G"}, {"A", "B", "C", "H", "I", "J"}, true},
        };
        for (const auto &c : cases) {
            World w;
            int id = 0;
            for (const char *name : {"A", "B", "C", "D", "E", "F", "G", "H", "I", "J"}) {
                const std::string relative = std::string("Music/") + name + ".mp3";
                const std::string number = std::to_string(++id);
                w.rekordbox.push_back(rb(number, relative));
                w.engine.push_back(en("e" + number, relative));
            }
            const auto place = [](std::vector<Track> &tracks, const std::string &list,
                                  const std::vector<std::string> &names) {
                for (std::size_t i = 0; i < names.size(); ++i) {
                    byKey(tracks, "music/" + lowerKey(names[i]) + ".mp3")
                        ->playlists.push_back({list, static_cast<int>(i)});
                }
            };
            place(w.rekordbox, "Before", c.before);
            place(w.engine, "Before", c.before);
            w.rekordboxPlaylists = {{"Before", false, 9}};
            w.enginePlaylists = {{"Before", false, 1}};
            const auto base = baselineOf(w);
            for (auto &t : w.rekordbox) {
                t.playlists.clear();
            }
            place(w.rekordbox, "After", c.now);
            w.rekordboxPlaylists = {{"After", false, 9}};
            const auto p = plan(w, base);
            std::vector<std::string> want;
            for (const auto &name : c.now) {
                want.push_back("music/" + lowerKey(name) + ".mp3");
            }
            if (c.unsure) {
                if (!p.playlistsToRename.empty()) {
                    std::cerr << "FAIL (" << c.what << "): planned as a rename\n";
                }
                assert(p.playlistsToRename.empty() && p.playlistsToCreate.empty() && p.playlistsToDelete.empty());
                assert(p.membership.empty());
                assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:9");
                for (const bool rekordboxSide : {true, false}) {
                    const auto q = answered(p, "playlist:9", rekordboxSide);
                    World after = w;
                    apply(after, q);
                    assert(!hasPlaylist(after, "Before") && hasPlaylist(after, "After"));
                    assert(engineOrder(after, "After") == want);
                    const auto record = recordAfterSave(base, w, q);
                    if (!recorded(record, 9) || recorded(record, 9)->members != want) {
                        std::cerr << "FAIL (" << c.what << "): the record does not hold rekordbox's list\n";
                    }
                    assert(recorded(record, 9) && recorded(record, 9)->members == want);
                    assert(plan(after, record).empty());
                }
                continue;
            }
            if (p.playlistsToRename.size() != 1) {
                std::cerr << "FAIL (" << c.what << "): not planned as a rename\n";
            }
            assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "Before"
                   && p.playlistsToRename[0].toPath == "After");
            assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.conflicts.empty());
            World after = w;
            apply(after, p);
            assert(engineOrder(after, "After") == want);
            assert(plan(after, recordAfterSave(base, w, p)).empty());
        }
        std::cout << "a reused id: a rename where half the tracks or more stay, a conflict where fewer do (#125) OK\n";
    }

    // #125, the issue's scenario: "House" (40 tracks) deleted in
    // rekordbox, a new "Warmup" (6 tracks, 3 of them from House) given its
    // id. Never a rename that takes 37 tracks out of Engine's House: one
    // conflict under the id naming both readings. Unanswered, the record
    // keeps House whole and the next analysis asks again. Answered either
    // way and saved, Engine holds Warmup as rekordbox has it, no House, and
    // nothing is left to offer.
    {
        World w;
        std::vector<std::string> house;
        for (int i = 1; i <= 40; ++i) {
            const std::string name = (i < 10 ? "H0" : "H") + std::to_string(i);
            w.rekordbox.push_back(rb(std::to_string(i), "Music/" + name + ".mp3", {{"House", i - 1}}));
            w.engine.push_back(en("e" + std::to_string(i), "Music/" + name + ".mp3", {{"House", i - 1}}));
            house.push_back("music/" + lowerKey(name) + ".mp3");
        }
        for (int i = 1; i <= 3; ++i) {
            const std::string name = "W" + std::to_string(i);
            w.rekordbox.push_back(rb(std::to_string(100 + i), "Music/" + name + ".mp3"));
            w.engine.push_back(en("e" + std::to_string(100 + i), "Music/" + name + ".mp3"));
        }
        w.rekordboxPlaylists = {{"House", false, 7}};
        w.enginePlaylists = {{"House", false, 1}};
        const auto base = baselineOf(w);
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        const std::vector<std::string> warmup = {"music/h01.mp3", "music/h02.mp3", "music/h03.mp3",
                                                 "music/w1.mp3",  "music/w2.mp3",  "music/w3.mp3"};
        for (std::size_t i = 0; i < warmup.size(); ++i) {
            byKey(w.rekordbox, warmup[i])->playlists.push_back({"Warmup", static_cast<int>(i)});
        }
        w.rekordboxPlaylists = {{"Warmup", false, 7}};

        const auto p = plan(w, base);
        for (const auto &r : p.playlistsToRename) {
            std::cerr << "FAIL: planned as the rename of " << r.fromPath << " to " << r.toPath << "\n";
        }
        assert(p.playlistsToRename.empty() && "never a silent rename");
        assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.membership.empty());
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        std::cout << "  #125: " << c.header.reasonText << "\n    [" << c.rekordboxSide << "] [" << c.engineSide << "]\n";
        assert(c.header.key == "playlist:7" && c.header.conflict);
        assert(c.header.reasonText.find("40 tracks") != std::string::npos
               && c.header.reasonText.find("3 of them") != std::string::npos
               && c.header.reasonText.find("lost 37 tracks") != std::string::npos);
        assert(c.rekordboxSide == "Delete \"House\" and create \"Warmup\" in Engine DJ");
        assert(c.engineSide == "Rename \"House\" to \"Warmup\" and give it rekordbox's tracks");
        assert(std::holds_alternative<PlaylistCreate>(c.rekordboxChoice.front()));
        assert(std::holds_alternative<PlaylistDelete>(c.rekordboxChoice.back()));
        assert(std::holds_alternative<PlaylistRename>(c.engineChoice.front()));
        assert(c.rekordboxChoice.size() == 1 + 6 + 1 && c.engineChoice.size() == 1 + 37 + 3);
        assert(p.engineOwnKept.empty() && "Engine DJ's House is the conflict's");

        // Unanswered: the record keeps House whole, and asks again.
        const auto open = recordAfterSave(base, w, p);
        assert(recorded(open, 7) && recorded(open, 7)->path == "House" && recorded(open, 7)->members == house);
        const auto again = plan(w, open);
        assert(again.playlistsToRename.empty() && again.conflicts.size() == 1
               && again.conflicts[0].header.key == "playlist:7");

        for (const bool rekordboxSide : {true, false}) {
            const auto q = answered(p, "playlist:7", rekordboxSide);
            if (rekordboxSide) {
                // The delete keeps its reused: key, so the page stages it
                // first, as #99's.
                bool keyed = false;
                for (const auto &d : q.playlistsToDelete) {
                    keyed = keyed || (d.path == "House" && d.header.key == "reused:7:House");
                }
                assert(keyed && "House's delete under the plan's own key");
            }
            World after = w;
            apply(after, q);
            assert(!hasPlaylist(after, "House"));
            assert(engineOrder(after, "Warmup") == warmup);
            const auto record = recordAfterSave(base, w, q);
            assert(recorded(record, 7) && recorded(record, 7)->path == "Warmup");
            // Exactly what was applied: rekordbox's Warmup, never House's
            // tracks under Warmup's id.
            if (recorded(record, 7)->members != warmup) {
                std::cerr << "FAIL (" << (rekordboxSide ? "rekordbox's" : "Engine DJ's") << " side): the record holds "
                          << recorded(record, 7)->members.size() << " tracks under Warmup, not its 6\n";
            }
            assert(recorded(record, 7)->members == warmup);
            assert(keysOfTheFileGrammar(record));
            const auto next = plan(after, record);
            assert(next.empty() && next.conflicts.empty() && next.engineOwnKept.empty());
            // rekordbox then puts H05 into Warmup and takes W1 out: both
            // offered as rekordbox's, ticked, and nothing else.
            World later = after;
            for (auto &t : later.rekordbox) {
                t.playlists.clear();
            }
            const std::vector<std::string> warmup2 = {"music/h01.mp3", "music/h02.mp3", "music/h03.mp3",
                                                      "music/w2.mp3",  "music/w3.mp3",  "music/h05.mp3"};
            for (std::size_t i = 0; i < warmup2.size(); ++i) {
                byKey(later.rekordbox, warmup2[i])->playlists.push_back({"Warmup", static_cast<int>(i)});
            }
            const auto edit = plan(later, record);
            std::multiset<std::string> edits;
            for (const auto &m : edit.membership) {
                assert(m.header.checkedByDefault
                       && (m.header.reason == EngineUpdateReason::RekordboxRemoved
                           || m.header.reason == EngineUpdateReason::RekordboxAdded));
                edits.insert((m.kind == MembershipEdit::Kind::Add ? "+" : "-") + m.pathKey);
            }
            for (const auto &c2 : edit.conflicts) {
                std::cerr << "FAIL: after rekordbox's edit, \"" << c2.header.reasonText << "\"\n";
            }
            assert(edit.conflicts.empty() && edit.playlistsToRename.empty() && edit.playlistsToCreate.empty()
                   && edit.playlistsToDelete.empty());
            assert((edits == std::multiset<std::string>{"+music/h05.mp3", "-music/w1.mp3"}));
            World edited = later;
            apply(edited, edit);
            assert(engineOrder(edited, "Warmup") == warmup2);
        }
        std::cout << "a reused id keeping 3 of 40 tracks: a conflict with both readings, never a rename (#125) OK\n";
    }

    // #125 and the DJ's own edits on the player: the record's "House" (id
    // 7) holds A, B and C; on the player X went into House since, and (b)
    // A came out; rekordbox gives 7 to "Warmup" with A and D. No question:
    // one rename keeps X in Warmup and leaves A out where Engine took it
    // out, and its text says so with the right counts; the record holds
    // rekordbox's Warmup, and the next analysis lists X (and A) as
    // Engine's own, nothing to write.
    for (const bool engineTookA : {false, true}) {
        World w;
        for (const char *name : {"A", "B", "C", "D", "X"}) {
            const std::string relative = std::string("Music/") + name + ".mp3";
            w.rekordbox.push_back(rb(name, relative));
            w.engine.push_back(en(std::string("e") + name, relative));
        }
        const auto key = [](const char *name) { return "music/" + lowerKey(name) + ".mp3"; };
        int at = 0;
        for (const char *name : {"A", "B", "C"}) {
            byKey(w.rekordbox, key(name))->playlists.push_back({"House", at});
            byKey(w.engine, key(name))->playlists.push_back({"House", at++});
        }
        w.rekordboxPlaylists = {{"House", false, 7}};
        w.enginePlaylists = {{"House", false, 1}};
        const auto base = baselineOf(w);
        byKey(w.engine, key("X"))->playlists.push_back({"House", 3});  // put in on the player
        if (engineTookA) {
            byKey(w.engine, key("A"))->playlists.clear();  // taken out on the player
        }
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        byKey(w.rekordbox, key("A"))->playlists.push_back({"Warmup", 0});
        byKey(w.rekordbox, key("D"))->playlists.push_back({"Warmup", 1});
        w.rekordboxPlaylists = {{"Warmup", false, 7}};

        const auto p = plan(w, base);
        // Engine's copy is not as recorded: both readings would keep X and
        // leave A out, so they write the same. No question, no delete (no
        // stop between a delete and the adds can lose X): one rename row,
        // ticked as any rename, saying what happens and why nothing is asked.
        for (const auto &c : p.conflicts) {
            std::cerr << "FAIL: asked \"" << c.header.reasonText << "\"\n";
        }
        assert(p.conflicts.empty() && p.playlistsToCreate.empty() && p.playlistsToDelete.empty());
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "House"
               && p.playlistsToRename[0].toPath == "Warmup" && p.playlistsToRename[0].header.key == "playlist:7"
               && p.playlistsToRename[0].header.checkedByDefault);
        const std::string &text = p.playlistsToRename[0].header.reasonText;
        std::cout << "  #125 " << (engineTookA ? "b" : "a") << ": " << text << "\n";
        const std::string tookOutText =
            engineTookA ? "; the 1 track taken out on the player (\"Music/A.mp3\") stays out" : "";
        assert(text
               == "rekordbox gave \"House\"'s id to \"Warmup\", which keeps 1 of its 3 tracks: Engine DJ's \"House\" "
                  "becomes \"Warmup\" with rekordbox's tracks, each after the track before it in rekordbox's list; "
                  "the 1 track added on the player (\"Music/X.mp3\") stays where it is"
                   + tookOutText
                   + ". \"House\" is not deleted, and this is not asked: a delete would lose what only Engine DJ's "
                     "copy holds, so either reading comes to this");
        const Deps want = engineTookA ? Deps{key("D"), key("X")} : Deps{key("A"), key("D"), key("X")};
        {
            const auto &q = p;
            World after = w;
            apply(after, q);
            const char *side = "the rename";
            if (engineOrder(after, "Warmup") != want) {
                std::cerr << "FAIL (" << side << " side): Warmup holds";
                for (const auto &k : engineOrder(after, "Warmup")) {
                    std::cerr << " " << k;
                }
                std::cerr << "\n";
            }
            assert(!hasPlaylist(after, "House") && engineOrder(after, "Warmup") == want);
            const auto record = recordAfterSave(base, w, q);
            assert(recorded(record, 7) && recorded(record, 7)->members == (Deps{key("A"), key("D")}));
            const auto next = plan(after, record);
            for (const auto &n : next.conflicts) {
                std::cerr << "FAIL (" << side << " side): then \"" << n.header.reasonText << "\"\n";
            }
            assert(next.conflicts.empty() && next.membership.empty() && next.playlistsToCreate.empty()
                   && next.playlistsToRename.empty() && next.playlistsToDelete.empty());
            std::set<std::string> owns;
            for (const auto &k : next.engineOwnKept) {
                if (k.playlistPath == "Warmup") {
                    owns.insert(k.header.key);
                }
            }
            std::set<std::string> wantOwn{"member:7:" + key("X")};
            if (engineTookA) {
                wantOwn.insert("member:7:" + key("A"));
            }
            assert(owns == wantOwn && "Engine DJ's own, nothing to write");
        }
    }
    std::cout << "a reused id with the DJ's edits on Engine DJ's copy: no question, one rename that keeps what was "
                 "added on the player and leaves out what was taken out (#125) OK\n";

    // #125 and what the plan cannot see in Engine's "House": (a) a file
    // with two Engine rows (C, a recorded member), (b) a streaming track,
    // (c) a file not on the stick. Each is in House on Engine only; no row
    // can move it, so House is not deleted: no question, one rename whose
    // text names it as staying where it is.
    for (const char *shape : {"two rows", "streaming", "not on the stick"}) {
        World w;
        for (const char *name : {"A", "B", "C", "D"}) {
            const std::string relative = std::string("Music/") + name + ".mp3";
            w.rekordbox.push_back(rb(name, relative));
            w.engine.push_back(en(std::string("e") + name, relative));
        }
        const auto key = [](const char *name) { return "music/" + lowerKey(name) + ".mp3"; };
        int at = 0;
        for (const char *name : {"A", "B", "C"}) {
            byKey(w.rekordbox, key(name))->playlists.push_back({"House", at});
            byKey(w.engine, key(name))->playlists.push_back({"House", at++});
        }
        w.rekordboxPlaylists = {{"House", false, 7}};
        w.enginePlaylists = {{"House", false, 1}};
        const auto base = baselineOf(w);
        std::string name;
        if (std::string(shape) == "two rows") {
            w.engine.push_back(en("eC2", "Music/C.mp3"));  // a second Engine row for C's file
            name = "music/c.mp3";
        } else if (std::string(shape) == "streaming") {
            Track s = en("eS", "Music/Stream.mp3", {{"House", 3}});
            s.filePath = "tidal://track/1";
            s.streamingSource = "tidal";
            s.title = "Streamed Song";
            w.engine.push_back(s);
            name = "Streamed Song";
        } else {
            Track y = en("eY", "Music/Away.mp3", {{"House", 3}});
            y.filePath = "/elsewhere/Away.mp3";
            y.title = "Away Song";
            w.engine.push_back(y);
            name = "Away Song";
        }
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        byKey(w.rekordbox, key("A"))->playlists.push_back({"Warmup", 0});
        byKey(w.rekordbox, key("D"))->playlists.push_back({"Warmup", 1});
        w.rekordboxPlaylists = {{"Warmup", false, 7}};

        const auto p = plan(w, base);
        for (const auto &conflict : p.conflicts) {
            if (conflict.header.key == "playlist:7") {
                std::cerr << "FAIL (" << shape << "): asked \"" << conflict.header.reasonText << "\"\n";
            } else {
                std::cout << "  (" << shape << ") also: " << conflict.header.reasonText << "\n";
            }
            assert(conflict.header.key != "playlist:7" && "nothing to ask under the id");
        }
        for (const auto &d : p.playlistsToDelete) {
            std::cerr << "FAIL (" << shape << "): \"" << d.path << "\" deleted with what the plan cannot see in it\n";
        }
        assert(p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].header.key == "playlist:7"
               && p.playlistsToRename[0].header.checkedByDefault);
        const std::string &text = p.playlistsToRename[0].header.reasonText;
        std::cout << "  #125 (" << shape << "): " << text << "\n";
        assert(text.find("; the 1 track Seabass cannot match (a file with two Engine DJ rows, a streaming track, or a "
                         "file not on the stick: \"" + name + "\") stays where it is")
               != std::string::npos);
        assert(text.find("added on the player") == std::string::npos && "nothing counted as the DJ's");
    }
    std::cout << "a reused id: what the plan cannot see keeps Engine DJ's playlist from being deleted, and is named "
                 "(#125) OK\n";

    // #125 and order: the record's House holds A, B and C; rekordbox gives
    // its id to Warmup with A and D. On the player House was (a) reordered
    // to C, B, A, or (b) given A a second time. The same tracks, but not
    // as recorded: a delete would lose the DJ's order or doubled entry, so
    // nothing is asked, and the rename's text says they stay.
    for (const bool doubled : {false, true}) {
        World w;
        for (const char *name : {"A", "B", "C", "D"}) {
            const std::string relative = std::string("Music/") + name + ".mp3";
            w.rekordbox.push_back(rb(name, relative));
            w.engine.push_back(en(std::string("e") + name, relative));
        }
        const auto key = [](const char *name) { return "music/" + lowerKey(name) + ".mp3"; };
        int at = 0;
        for (const char *name : {"A", "B", "C"}) {
            byKey(w.rekordbox, key(name))->playlists.push_back({"House", at});
            byKey(w.engine, key(name))->playlists.push_back({"House", at++});
        }
        w.rekordboxPlaylists = {{"House", false, 7}};
        w.enginePlaylists = {{"House", false, 1}};
        const auto base = baselineOf(w);
        if (doubled) {
            byKey(w.engine, key("A"))->playlists.push_back({"House", 3});
        } else {
            byKey(w.engine, key("A"))->playlists = {{"House", 2}};
            byKey(w.engine, key("C"))->playlists = {{"House", 0}};
        }
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        byKey(w.rekordbox, key("A"))->playlists.push_back({"Warmup", 0});
        byKey(w.rekordbox, key("D"))->playlists.push_back({"Warmup", 1});
        w.rekordboxPlaylists = {{"Warmup", false, 7}};
        const auto p = plan(w, base);
        for (const auto &c : p.conflicts) {
            std::cerr << "FAIL (" << (doubled ? "doubled" : "reordered") << "): asked \"" << c.header.reasonText
                      << "\"\n";
        }
        assert(p.conflicts.empty() && p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].header.checkedByDefault);
        const std::string &text = p.playlistsToRename[0].header.reasonText;
        std::cout << "  #125 (" << (doubled ? "doubled" : "reordered") << "): " << text << "\n";
        assert(text.find("; its tracks as moved or doubled on the player stay as they are") != std::string::npos);
    }
    std::cout << "a reused id: a reorder or a doubled entry on the player is the DJ's too, never lost to a delete "
                 "(#125) OK\n";

    // #125's numbers are the decision's: the record's House holds A to D,
    // and declines E for it (so rekordbox's House held E too); rekordbox
    // gives its id to Warmup with A, E and F: 2 of the 5 kept, under half.
    // The question says 5 and 2, and the rename where Engine's copy holds
    // X says "keeps 2 of its 5 tracks".
    for (const bool withX : {false, true}) {
        World w;
        for (const char *name : {"A", "B", "C", "D", "E", "F", "X"}) {
            const std::string relative = std::string("Music/") + name + ".mp3";
            w.rekordbox.push_back(rb(name, relative));
            w.engine.push_back(en(std::string("e") + name, relative));
        }
        const auto key = [](const char *name) { return "music/" + lowerKey(name) + ".mp3"; };
        int at = 0;
        for (const char *name : {"A", "B", "C", "D"}) {
            byKey(w.rekordbox, key(name))->playlists.push_back({"House", at});
            byKey(w.engine, key(name))->playlists.push_back({"House", at++});
        }
        w.rekordboxPlaylists = {{"House", false, 7}};
        w.enginePlaylists = {{"House", false, 1}};
        auto base = baselineOf(w);
        base.declined["member:7:" + key("E")] = "declined for House";
        if (withX) {
            byKey(w.engine, key("X"))->playlists.push_back({"House", 4});
        }
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        at = 0;
        for (const char *name : {"A", "E", "F"}) {
            byKey(w.rekordbox, key(name))->playlists.push_back({"Warmup", at++});
        }
        w.rekordboxPlaylists = {{"Warmup", false, 7}};
        const auto p = plan(w, base);
        if (!withX) {
            assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:7");
            const std::string &text = p.conflicts[0].header.reasonText;
            std::cout << "  #125 (declined E): " << text << "\n";
            assert(text.find("\"House\" (5 tracks) to \"Warmup\" (3 tracks, 2 of them from \"House\")")
                       != std::string::npos
                   && text.find("lost 3 tracks") != std::string::npos);
        } else {
            assert(p.conflicts.empty() && p.playlistsToRename.size() == 1);
            const std::string &text = p.playlistsToRename[0].header.reasonText;
            std::cout << "  #125 (declined E, X): " << text << "\n";
            assert(text.find("\"Warmup\", which keeps 2 of its 5 tracks:") != std::string::npos);
        }
    }
    std::cout << "a reused id: the texts count what the decision counts, declined tracks too (#125) OK\n";

    // #128 before #125: the record's House (id 7, H01 to H10) and the
    // empty folder "Old" (id 30); Engine DJ deleted Old; rekordbox gives
    // House's id to "Old/Warmup", keeping 3 of House's tracks. Engine
    // cannot hold Warmup inside Old until Old exists again, whichever
    // reading of the id, so that is the question: the folder made again
    // and House moved in as Warmup, or House left where it is. Never #125's
    // question, whose Engine answer would fail the save and whose rekordbox
    // answer would make Old again without saying so.
    {
        World w;
        for (int i = 1; i <= 10; ++i) {
            const std::string name = (i < 10 ? "H0" : "H") + std::to_string(i);
            w.rekordbox.push_back(rb(std::to_string(i), "Music/" + name + ".mp3", {{"House", i - 1}}));
            w.engine.push_back(en("e" + std::to_string(i), "Music/" + name + ".mp3", {{"House", i - 1}}));
        }
        w.rekordbox.push_back(rb("11", "Music/W1.mp3"));
        w.engine.push_back(en("e11", "Music/W1.mp3"));
        w.rekordboxPlaylists = {{"Old", true, 30}, {"House", false, 7}};
        w.enginePlaylists = {{"Old", true, 1}, {"House", false, 1}};
        const auto base = baselineOf(w);
        w.enginePlaylists = {{"House", false, 1}};  // Engine DJ deleted Old
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        int at = 0;
        for (const char *k : {"music/h01.mp3", "music/h02.mp3", "music/h03.mp3", "music/w1.mp3"}) {
            byKey(w.rekordbox, k)->playlists.push_back({"Old/Warmup", at++});
        }
        w.rekordboxPlaylists = {{"Old", true, 30}, {"Old/Warmup", false, 7}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.empty() && p.playlistsToCreate.empty() && p.playlistsToDelete.empty());
        const EngineUpdateConflict *c = nullptr;
        for (const auto &conflict : p.conflicts) {
            if (conflict.header.key == "playlist:7") {
                c = &conflict;
            }
        }
        assert(c);
        std::cout << "  #128 then #125: " << c->header.reasonText << "\n    [" << c->rekordboxSide << "] ["
                  << c->engineSide << "]\n";
        if (c->header.reasonText.find("cannot tell") != std::string::npos) {
            std::cerr << "FAIL: #125's question, though Warmup's folder is one Engine DJ deleted\n";
        }
        assert(c->header.reasonText
               == "rekordbox moved this playlist from \"House\" to \"Old/Warmup\", into \"Old\", which Engine DJ deleted "
                  "since Seabass last recorded the stick; moving it there makes the folder again");
        assert(c->rekordboxSide == "Make \"Old\" again and move \"House\" into it as \"Warmup\"");
        assert(c->engineSide == "Leave \"House\" where it is in Engine DJ");
        assert(c->rekordboxChoice.size() == 2 && c->engineChoice.empty());
        const auto *make = std::get_if<PlaylistCreate>(&c->rekordboxChoice[0]);
        const auto *move = std::get_if<PlaylistRename>(&c->rekordboxChoice[1]);
        assert(make && make->path == "Old" && make->folder);
        assert(move && move->fromPath == "House" && move->toPath == "Old/Warmup");
    }
    std::cout << "a reused id moved into a folder Engine DJ deleted: #128's question, which says the folder is made "
                 "again (#125, #128) OK\n";

    // #99: an id rekordbox gave to an item of the other kind. A playlist's
    // id to a folder (with a playlist of its own inside), and a folder's to
    // a playlist: never a rename; the old item deleted, the new created.
    // A folder that holds something of Engine's cannot be deleted plainly:
    // as before, a rename.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Old", 0}}), rb("2", "Music/B.mp3", {{"Old", 1}}),
                       rb("3", "Music/C.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}}), en("e2", "Music/B.mp3", {{"Old", 1}}),
                    en("e3", "Music/C.mp3")};
        w.rekordboxPlaylists = {{"Old", false, 5}};
        w.enginePlaylists = {{"Old", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox[0].playlists.clear();
        w.rekordbox[1].playlists.clear();
        w.rekordbox[2].playlists = {{"NewF/Kid", 0}};
        w.rekordboxPlaylists = {{"NewF", true, 5}, {"NewF/Kid", false, 6}};
        const auto p = plan(w, base);
        if (!p.playlistsToRename.empty()) {
            std::cerr << "FAIL: a playlist's id given to a folder renames \"" << p.playlistsToRename[0].fromPath
                      << "\" to \"" << p.playlistsToRename[0].toPath << "\"\n";
        }
        assert(p.playlistsToRename.empty());
        assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].path == "Old");
        assert(p.playlistsToCreate.size() == 2 && p.playlistsToCreate[0].path == "NewF" && p.playlistsToCreate[0].folder);
        assert(p.playlistsToCreate[1].path == "NewF/Kid" && p.playlistsToCreate[1].header.dependsOn == Deps{"playlist:5"});
        World after = w;
        apply(after, p);
        assert(!hasPlaylist(after, "Old") && engineOrder(after, "NewF/Kid") == Deps{"music/c.mp3"});
        assert(plan(after, recordAfterSave(base, w, p)).empty());
        // Both declined: the record holds neither item of id 5.
        assert(p.playlistsToDelete[0].header.key == "reused:5:Old");
        const auto declined = recordAfterSave(base, w, p, {"playlist:5", "reused:5:Old"});
        assert(!recorded(declined, 5) && keysOfTheFileGrammar(declined));

        for (const bool engineHoldsSomething : {false, true}) {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3")};
            v.engine = {en("e1", "Music/A.mp3")};
            v.rekordboxPlaylists = {{"OldF", true, 7}};
            v.enginePlaylists = {{"OldF", true, 1}};
            const auto vbase = baselineOf(v);
            if (engineHoldsSomething) {
                v.enginePlaylists.push_back({"OldF/Own", false, 1});
            }
            v.rekordbox[0].playlists = {{"NewP", 0}};
            v.rekordboxPlaylists = {{"NewP", false, 7}};
            const auto q = plan(v, vbase);
            if (engineHoldsSomething) {
                // #124: never a rename; the refusal of the next case.
                assert(q.playlistsToRename.empty());
                assert(q.playlistsToDelete.empty() && q.playlistsToCreate.empty());
                assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "playlist:7");
                continue;
            }
            assert(q.playlistsToRename.empty());
            assert(q.playlistsToDelete.size() == 1 && q.playlistsToDelete[0].path == "OldF" && q.playlistsToDelete[0].folder);
            assert(q.playlistsToCreate.size() == 1 && q.playlistsToCreate[0].path == "NewP" && !q.playlistsToCreate[0].folder);
            World vafter = v;
            apply(vafter, q);
            assert(!hasPlaylist(vafter, "OldF") && engineOrder(vafter, "NewP") == Deps{"music/a.mp3"});
            assert(plan(vafter, recordAfterSave(vbase, v, q)).empty());
        }
        std::cout << "an id reused across playlist and folder: delete and create, as before where unsafe (#99) OK\n";
    }

    // #124: an id whose kind changed between the record and the export is
    // never a rename.
    //   a: the record's empty folder "OldF" (id 7), which Engine's reader
    //      gives as a playlist holding nothing; rekordbox gives 7 to the
    //      new playlist "NewP": OldF deleted, NewP created.
    //   b: the reverse, the record's playlist "OldP" (id 8, A) given to
    //      the new folder "NewF", with Engine's OldP holding B too since
    //      the record: Engine's copy cannot be deleted plainly, so one
    //      refusal under the id that says why, nothing written, and
    //      Engine's OldP accounted for by it.
    //   c: the record's folder "OldF", which Engine no longer has: only
    //      the create, no conflict that calls it a rename.
    //   d: the record's folder "OldF" with Engine's own playlist inside:
    //      the refusal, as in b.
    {
        const auto folderToPlaylist = [](bool engineHasIt, bool engineHoldsSomething) {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3")};
            v.engine = {en("e1", "Music/A.mp3")};
            v.rekordboxPlaylists = {{"OldF", true, 7}};
            const auto vbase = baselineOf(v);
            if (engineHasIt) {
                v.enginePlaylists = {{"OldF", false, 1}};  // an empty folder, as Engine's reader gives it
            }
            if (engineHoldsSomething) {
                v.enginePlaylists = {{"OldF", true, 1}, {"OldF/Own", false, 1}};
            }
            v.rekordbox[0].playlists = {{"NewP", 0}};
            v.rekordboxPlaylists = {{"NewP", false, 7}};
            return std::make_pair(v, vbase);
        };
        {
            const auto [v, vbase] = folderToPlaylist(true, false);
            const auto q = plan(v, vbase);
            if (!q.playlistsToRename.empty()) {
                std::cerr << "FAIL (a): the folder's id given to a playlist renames \"" << q.playlistsToRename[0].fromPath
                          << "\" to \"" << q.playlistsToRename[0].toPath << "\"\n";
            }
            assert(q.playlistsToRename.empty());
            assert(q.playlistsToDelete.size() == 1 && q.playlistsToDelete[0].path == "OldF");
            assert(q.playlistsToDelete[0].header.key == "reused:7:OldF" && q.playlistsToDelete[0].header.checkedByDefault);
            assert(q.playlistsToCreate.size() == 1 && q.playlistsToCreate[0].path == "NewP");
            assert(q.playlistsToCreate[0].header.key == "playlist:7" && !q.playlistsToCreate[0].folder);
            assert(q.conflicts.empty());
            World after = v;
            apply(after, q);
            assert(!hasPlaylist(after, "OldF") && engineOrder(after, "NewP") == Deps{"music/a.mp3"});
            const auto record = recordAfterSave(vbase, v, q);
            assert(keysOfTheFileGrammar(record));
            assert(plan(after, record).empty());
        }
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}}), rb("2", "Music/B.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}}), en("e2", "Music/B.mp3")};
            v.rekordboxPlaylists = {{"OldP", false, 8}};
            v.enginePlaylists = {{"OldP", false, 1}};
            const auto vbase = baselineOf(v);
            v.engine[1].playlists = {{"OldP", 1}};  // Engine DJ added B since the record
            v.rekordbox[0].playlists.clear();
            v.rekordboxPlaylists = {{"NewF", true, 8}};
            const auto q = plan(v, vbase);
            if (!q.playlistsToRename.empty()) {
                std::cerr << "FAIL (b): the playlist's id given to a folder renames \"" << q.playlistsToRename[0].fromPath
                          << "\" to \"" << q.playlistsToRename[0].toPath << "\"\n";
            }
            assert(q.playlistsToRename.empty());
            assert(q.playlistsToDelete.empty() && q.playlistsToCreate.empty() && q.membership.empty());
            assert(q.conflicts.size() == 1);
            const auto &c = q.conflicts[0];
            std::cout << "  #124 b: " << c.header.reasonText << "\n";
            assert(c.header.key == "playlist:8" && c.header.conflict && !c.header.checkedByDefault);
            assert(c.rekordboxChoice.empty() && c.engineChoice.empty() && "a refusal");
            assert(c.header.reason == EngineUpdateReason::BothChanged);
            assert(c.header.reasonText
                   == "rekordbox gave the id of the playlist \"OldP\" to the new folder \"NewF\", so it is no rename; "
                      "Engine DJ's \"OldP\" is not as Seabass last recorded it, so Seabass does not delete it: delete "
                      "or rename it in Engine DJ, then sync again");
            assert(q.engineOwnKept.empty() && "Engine DJ's OldP is accounted for by the refusal");
            // The record keeps the old playlist under the id: the refusal
            // comes back until Engine's copy is out of the way.
            const auto record = recordAfterSave(vbase, v, q);
            assert(recorded(record, 8) && recorded(record, 8)->path == "OldP");
            assert(keysOfTheFileGrammar(record));
            // Kept whole, its tracks with it, so the next analysis refuses
            // for the same reason.
            if (recorded(record, 8)->folder || recorded(record, 8)->members != Deps{"music/a.mp3"}) {
                std::cerr << "FAIL (b): the record keeps \"OldP\" with " << recorded(record, 8)->members.size()
                          << " member(s)\n";
            }
            assert(!recorded(record, 8)->folder && recorded(record, 8)->members == Deps{"music/a.mp3"});
            const auto again = plan(v, record);
            assert(again.conflicts.size() == 1 && again.conflicts[0].header.reasonText == c.header.reasonText);
            // Renamed in Engine DJ: nothing at the old path, so the folder
            // is created and Engine's renamed copy is Engine's own.
            World renamed = v;
            renamed.enginePlaylists = {{"Kept", false, 1}};
            for (auto &t : renamed.engine) {
                for (auto &m : t.playlists) {
                    m.name = "Kept";
                }
            }
            const auto later = plan(renamed, record);
            assert(later.conflicts.empty() && later.playlistsToRename.empty() && later.playlistsToDelete.empty());
            assert(later.playlistsToCreate.size() == 1 && later.playlistsToCreate[0].path == "NewF"
                   && later.playlistsToCreate[0].folder);
        }
        {
            const auto [v, vbase] = folderToPlaylist(false, false);
            const auto q = plan(v, vbase);
            for (const auto &c : q.conflicts) {
                std::cerr << "FAIL (c): conflict \"" << c.header.reasonText << "\"\n";
            }
            assert(q.playlistsToRename.empty() && q.conflicts.empty() && q.playlistsToDelete.empty());
            assert(q.playlistsToCreate.size() == 1 && q.playlistsToCreate[0].path == "NewP");
            assert(q.playlistsToCreate[0].header.reason == EngineUpdateReason::RekordboxAdded);
            assert(q.membership.size() == 1 && q.membership[0].pathKey == "music/a.mp3");
            World after = v;
            apply(after, q);
            assert(plan(after, recordAfterSave(vbase, v, q)).empty());
        }
        {
            const auto [v, vbase] = folderToPlaylist(true, true);
            const auto q = plan(v, vbase);
            assert(q.playlistsToRename.empty() && q.playlistsToDelete.empty() && q.playlistsToCreate.empty());
            assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "playlist:7");
            assert(q.conflicts[0].rekordboxChoice.empty() && q.conflicts[0].engineChoice.empty());
            std::cout << "  #124 d: " << q.conflicts[0].header.reasonText << "\n";
            assert(q.conflicts[0].header.reasonText
                   == "rekordbox gave the id of the folder \"OldF\" to the new playlist \"NewP\", so it is no rename; "
                      "Engine DJ's \"OldF\" is not as Seabass last recorded it, so Seabass does not delete it: delete "
                      "or rename it in Engine DJ, then sync again");
            // Engine's own playlist inside is still listed as Engine's own.
            assert(q.engineOwnKept.size() == 1 && q.engineOwnKept[0].playlistPath == "OldF/Own");
            // Saved with the refusal open: the record keeps the folder
            // under the id, and the next analysis refuses again.
            const auto record = recordAfterSave(vbase, v, q);
            assert(keysOfTheFileGrammar(record));
            assert(recorded(record, 7) && recorded(record, 7)->path == "OldF" && recorded(record, 7)->folder);
            const auto again = plan(v, record);
            assert(again.playlistsToRename.empty() && again.playlistsToCreate.empty());
            assert(again.conflicts.size() == 1 && again.conflicts[0].header.reasonText == q.conflicts[0].header.reasonText);
        }
        // e: the recorded playlist "OldP" (id 8, A), as Engine has it, given
        //    to the new folder "P/NewF" inside the new folder "P": the
        //    create waits for P (a refusal that says so), P is created.
        //    Saved, the record keeps OldP with A, so the next analysis
        //    finds the pair plain: OldP deleted, P/NewF created.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}})};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}})};
            v.rekordboxPlaylists = {{"OldP", false, 8}};
            v.enginePlaylists = {{"OldP", false, 1}};
            const auto vbase = baselineOf(v);
            v.rekordbox[0].playlists.clear();
            v.rekordboxPlaylists = {{"P", true, 20}, {"P/NewF", true, 8}};
            const auto q = plan(v, vbase);
            assert(q.playlistsToRename.empty() && q.playlistsToDelete.empty());
            assert(q.playlistsToCreate.size() == 1 && q.playlistsToCreate[0].path == "P");
            assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "playlist:8");
            std::cout << "  #124 e: " << q.conflicts[0].header.reasonText << "\n";
            assert(q.conflicts[0].header.reasonText
                   == "rekordbox gave the id of the playlist \"OldP\" to the new folder \"P/NewF\", so it is no "
                      "rename; its folder \"P\" is not in Engine DJ yet, so Seabass does not replace the one with the "
                      "other in this save: save the rest, then sync again");
            assert(q.conflicts[0].header.dependsOn == Deps{"playlist:20"} && "the new parent's create, kept");
            World after = v;
            apply(after, q);
            const auto record = recordAfterSave(vbase, v, q);
            assert(recorded(record, 8) && recorded(record, 8)->members == Deps{"music/a.mp3"});
            const auto next = plan(after, record);
            for (const auto &c : next.conflicts) {
                std::cerr << "FAIL (e): after the save, \"" << c.header.reasonText << "\"\n";
            }
            assert(next.conflicts.empty());
            assert(next.playlistsToDelete.size() == 1 && next.playlistsToDelete[0].header.key == "reused:8:OldP");
            assert(next.playlistsToCreate.size() == 1 && next.playlistsToCreate[0].path == "P/NewF");
        }
        // f: as b, the new folder holding a playlist of its own, "NewF/C"
        //    with B, the folder inside the new folder "P". Nothing inside
        //    the refused folder is planned to be written: C is a refusal
        //    of its own, so no save makes NewF through it. Each refusal
        //    keeps its parents' rows as dependencies.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}}), rb("2", "Music/B.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}}), en("e2", "Music/B.mp3")};
            v.rekordboxPlaylists = {{"OldP", false, 8}};
            v.enginePlaylists = {{"OldP", false, 1}};
            const auto vbase = baselineOf(v);
            v.engine[1].playlists = {{"OldP", 1}};  // Engine DJ added B since the record
            v.rekordbox[0].playlists.clear();
            v.rekordbox[1].playlists = {{"P/NewF/C", 0}};
            v.rekordboxPlaylists = {{"P", true, 20}, {"P/NewF", true, 8}, {"P/NewF/C", false, 9}};
            const auto q = plan(v, vbase);
            for (const auto &c : q.playlistsToCreate) {
                if (c.path != "P") {
                    std::cerr << "FAIL (f): \"" << c.path << "\" is created inside the refused folder\n";
                }
            }
            assert(q.playlistsToCreate.size() == 1 && q.playlistsToCreate[0].path == "P");
            assert(q.membership.empty() && q.playlistsToRename.empty() && q.playlistsToDelete.empty());
            assert(q.conflicts.size() == 2);
            for (const auto &c : q.conflicts) {
                assert(c.rekordboxChoice.empty() && c.engineChoice.empty() && "refusals");
                assert(std::count(c.header.dependsOn.begin(), c.header.dependsOn.end(), "playlist:20") == 1);
            }
            assert(q.conflicts[0].header.key == "playlist:8" && q.conflicts[1].header.key == "playlist:9");
            std::cout << "  #124 f: " << q.conflicts[1].header.reasonText << "\n";
            assert(q.conflicts[1].header.reasonText
                   == "Seabass does not make its folder \"P/NewF\" in this save (see that row), so not this "
                      "playlist either");
            // Saved: the record knows nothing of C, so it is offered as
            // new once its folder is made.
            const auto record = recordAfterSave(vbase, v, q);
            assert(!recorded(record, 9));
        }
        // g: the recorded folder "OldF" (id 7) still holds its recorded
        //    playlist "OldF/X" (id 11, A), which rekordbox deleted; the
        //    folder's id went to the new playlist "NewP". X's delete is
        //    offered; the refusal says a save with it ticked clears the
        //    way, and after that save the pair is plain.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldF/X", 0}}), rb("2", "Music/B.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldF/X", 0}}), en("e2", "Music/B.mp3")};
            v.rekordboxPlaylists = {{"OldF", true, 7}, {"OldF/X", false, 11}};
            v.enginePlaylists = {{"OldF", true, 1}, {"OldF/X", false, 1}};
            const auto vbase = baselineOf(v);
            v.rekordbox[0].playlists.clear();
            v.rekordbox[1].playlists = {{"NewP", 0}};
            v.rekordboxPlaylists = {{"NewP", false, 7}};
            const auto q = plan(v, vbase);
            assert(q.playlistsToRename.empty() && q.playlistsToCreate.empty());
            assert(q.playlistsToDelete.size() == 1 && q.playlistsToDelete[0].path == "OldF/X");
            assert(q.playlistsToDelete[0].header.key == "playlist:11" && q.playlistsToDelete[0].header.checkedByDefault);
            assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "playlist:7");
            std::cout << "  #124 g: " << q.conflicts[0].header.reasonText << "\n";
            assert(q.conflicts[0].header.reasonText
                   == "rekordbox gave the id of the folder \"OldF\" to the new playlist \"NewP\", so it is no "
                      "rename; Engine DJ's \"OldF\" still holds what rekordbox moved out of it or deleted from it, "
                      "offered here, so Seabass does not delete the folder yet: save with those ticked, then sync "
                      "again");
            World after = v;
            apply(after, q);
            const auto record = recordAfterSave(vbase, v, q);
            const auto next = plan(after, record);
            assert(next.conflicts.empty() && next.playlistsToRename.empty());
            assert(next.playlistsToDelete.size() == 1 && next.playlistsToDelete[0].header.key == "reused:7:OldF");
            assert(next.playlistsToCreate.size() == 1 && next.playlistsToCreate[0].path == "NewP");
        }
        // h: as b, and the recorded playlist "P" (id 9, X and Y, as Engine
        //    has it) moved by rekordbox into the refused folder "NewF",
        //    where rekordbox also took Y out and put Z in. P's move is a
        //    refusal of its own; while it is open the record keeps P whole
        //    (X and Y) and Engine's P is accounted for by it, not listed as
        //    Engine's own. Once Engine's OldP is out of the way, P moves
        //    and rekordbox's changes are offered as rekordbox's.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}}), rb("2", "Music/B.mp3"),
                           rb("3", "Music/X.mp3", {{"P", 0}}), rb("4", "Music/Y.mp3", {{"P", 1}}),
                           rb("5", "Music/Z.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}}), en("e2", "Music/B.mp3"),
                        en("e3", "Music/X.mp3", {{"P", 0}}), en("e4", "Music/Y.mp3", {{"P", 1}}),
                        en("e5", "Music/Z.mp3")};
            v.rekordboxPlaylists = {{"OldP", false, 8}, {"P", false, 9}};
            v.enginePlaylists = {{"OldP", false, 1}, {"P", false, 1}};
            const auto vbase = baselineOf(v);
            v.engine[1].playlists = {{"OldP", 1}};  // Engine DJ added B since the record
            v.rekordbox[0].playlists.clear();
            v.rekordbox[2].playlists = {{"NewF/P", 0}};
            v.rekordbox[3].playlists.clear();
            v.rekordbox[4].playlists = {{"NewF/P", 1}};
            v.rekordboxPlaylists = {{"NewF", true, 8}, {"NewF/P", false, 9}};
            const auto q = plan(v, vbase);
            assert(q.playlistsToRename.empty() && q.playlistsToCreate.empty() && q.membership.empty());
            assert(q.conflicts.size() == 2 && q.conflicts[1].header.key == "playlist:9");
            const auto listedAsOwn = [](const EngineUpdateProposal &p) {
                return std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(),
                                   [](const auto &k) { return k.engineOnlyPlaylist && k.playlistPath == "P"; });
            };
            if (listedAsOwn(q)) {
                std::cerr << "FAIL (h): Engine DJ's \"P\" is listed as Engine DJ's own while its move is refused\n";
            }
            assert(!listedAsOwn(q));
            const auto record = recordAfterSave(vbase, v, q);
            assert(keysOfTheFileGrammar(record));
            assert(recorded(record, 9) && recorded(record, 9)->path == "P");
            if (recorded(record, 9)->members != (Deps{"music/x.mp3", "music/y.mp3"})) {
                std::cerr << "FAIL (h): the record holds \"P\" with " << recorded(record, 9)->members.size()
                          << " member(s), not X and Y\n";
            }
            assert(recorded(record, 9)->members == (Deps{"music/x.mp3", "music/y.mp3"}));
            const auto again = plan(v, record);
            assert(again.conflicts.size() == 2 && !listedAsOwn(again));
            // Engine DJ renames OldP out of the way.
            World cleared = v;
            for (auto &pl : cleared.enginePlaylists) {
                if (pl.path == "OldP") {
                    pl.path = "Kept";
                }
            }
            for (auto &t : cleared.engine) {
                for (auto &m : t.playlists) {
                    if (m.name == "OldP") {
                        m.name = "Kept";
                    }
                }
            }
            const auto later = plan(cleared, recordAfterSave(record, v, again));
            assert(later.conflicts.empty());
            assert(later.playlistsToRename.size() == 1 && later.playlistsToRename[0].fromPath == "P"
                   && later.playlistsToRename[0].toPath == "NewF/P");
            std::multiset<std::string> edits;
            for (const auto &m : later.membership) {
                assert(m.header.checkedByDefault
                       && (m.header.reason == EngineUpdateReason::RekordboxRemoved
                           || m.header.reason == EngineUpdateReason::RekordboxAdded));
                edits.insert((m.kind == MembershipEdit::Kind::Add ? "+" : "-") + m.pathKey);
            }
            for (const auto &k : later.engineOwnKept) {
                if (k.playlistPath == "NewF/P") {
                    std::cerr << "FAIL (h): \"" << k.header.reasonText << "\"\n";
                }
            }
            assert((edits == std::multiset<std::string>{"-music/y.mp3", "+music/z.mp3"}));
        }
        // i: as g, but rekordbox moved "OldF/X" out to "X" rather than
        //    deleting it: X's move is offered, and the refusal says a save
        //    with it ticked clears the way, not to delete or rename the
        //    folder in Engine DJ. After that save the pair is plain.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldF/X", 0}}), rb("2", "Music/B.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldF/X", 0}}), en("e2", "Music/B.mp3")};
            v.rekordboxPlaylists = {{"OldF", true, 7}, {"OldF/X", false, 11}};
            v.enginePlaylists = {{"OldF", true, 1}, {"OldF/X", false, 1}};
            const auto vbase = baselineOf(v);
            v.rekordbox[0].playlists = {{"X", 0}};
            v.rekordbox[1].playlists = {{"NewP", 0}};
            v.rekordboxPlaylists = {{"X", false, 11}, {"NewP", false, 7}};
            const auto q = plan(v, vbase);
            assert(q.playlistsToCreate.empty() && q.playlistsToDelete.empty());
            assert(q.playlistsToRename.size() == 1 && q.playlistsToRename[0].fromPath == "OldF/X"
                   && q.playlistsToRename[0].toPath == "X");
            assert(q.conflicts.size() == 1 && q.conflicts[0].header.key == "playlist:7");
            std::cout << "  #124 i: " << q.conflicts[0].header.reasonText << "\n";
            assert(q.conflicts[0].header.reasonText
                   == "rekordbox gave the id of the folder \"OldF\" to the new playlist \"NewP\", so it is no "
                      "rename; Engine DJ's \"OldF\" still holds what rekordbox moved out of it or deleted from it, "
                      "offered here, so Seabass does not delete the folder yet: save with those ticked, then sync "
                      "again");
            World after = v;
            apply(after, q);
            const auto record = recordAfterSave(vbase, v, q);
            const auto next = plan(after, record);
            assert(next.conflicts.empty() && next.playlistsToRename.empty());
            assert(next.playlistsToDelete.size() == 1 && next.playlistsToDelete[0].header.key == "reused:7:OldF");
            assert(next.playlistsToCreate.size() == 1 && next.playlistsToCreate[0].path == "NewP");
        }
        // j: the recorded playlist "OldP" (id 8, A), as Engine has it, given
        //    to the new folder "P/NewF" inside the recorded folder "P" (id
        //    20), which Engine DJ deleted since the record. No save makes P
        //    on its own, so a refusal would come back at every sync: a
        //    conflict under the id the DJ can answer. Unanswered, the record
        //    keeps OldP and it is asked again. rekordbox's side deletes OldP
        //    (under its reused: key) and makes P/NewF with its folder;
        //    Engine's side leaves Engine as it is. Either way the next
        //    analysis asks nothing about it.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}})};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}})};
            v.rekordboxPlaylists = {{"P", true, 20}, {"OldP", false, 8}};
            v.enginePlaylists = {{"P", true, 1}, {"OldP", false, 1}};
            const auto vbase = baselineOf(v);
            v.enginePlaylists = {{"OldP", false, 1}};  // Engine DJ deleted P
            v.rekordbox[0].playlists.clear();
            v.rekordboxPlaylists = {{"P", true, 20}, {"P/NewF", true, 8}};
            const auto q = plan(v, vbase);
            assert(q.playlistsToRename.empty() && q.playlistsToDelete.empty() && q.playlistsToCreate.empty());
            const auto conflictOf = [](const EngineUpdateProposal &p) -> const EngineUpdateConflict * {
                for (const auto &c : p.conflicts) {
                    if (c.header.key == "playlist:8") {
                        return &c;
                    }
                }
                return nullptr;
            };
            const EngineUpdateConflict *c = conflictOf(q);
            assert(c);
            std::cout << "  #124 j: " << c->header.reasonText << "\n    [" << c->rekordboxSide << "] ["
                      << c->engineSide << "]\n";
            if (c->rekordboxChoice.empty()) {
                std::cerr << "FAIL (j): a refusal that comes back at every sync\n";
            }
            assert(c->rekordboxChoice.size() == 2 && c->engineChoice.empty());
            const auto *del = std::get_if<PlaylistDelete>(&c->rekordboxChoice[0]);
            const auto *make = std::get_if<PlaylistCreate>(&c->rekordboxChoice[1]);
            assert(del && del->path == "OldP" && del->header.key == "reused:8:OldP");
            assert(make && make->path == "P/NewF" && make->folder);
            assert(c->header.reasonText
                   == "rekordbox gave the id of the playlist \"OldP\" to the new folder \"P/NewF\", so it is no "
                      "rename; its folder \"P\" is not in Engine DJ, so creating it makes the folder too");
            // Unanswered: the record keeps OldP, and it is asked again.
            const auto open = recordAfterSave(vbase, v, q);
            assert(recorded(open, 8) && recorded(open, 8)->path == "OldP" && !recorded(open, 8)->folder);
            const auto again = plan(v, open);
            assert(conflictOf(again) && !conflictOf(again)->rekordboxChoice.empty());
            {
                const auto a = answered(q, "playlist:8", true);
                World after = v;
                apply(after, a);
                after.enginePlaylists.push_back({"P", true, 1});  // the create makes its folder
                assert(!hasPlaylist(after, "OldP") && hasPlaylist(after, "P/NewF"));
                const auto record = recordAfterSave(vbase, v, a);
                assert(keysOfTheFileGrammar(record));
                assert(recorded(record, 8) && recorded(record, 8)->path == "P/NewF" && recorded(record, 8)->folder);
                const auto next = plan(after, record);
                assert(next.empty() && next.conflicts.empty());
            }
            {
                const auto e = answered(q, "playlist:8", false);
                World after = v;
                apply(after, e);
                assert(hasPlaylist(after, "OldP") && !hasPlaylist(after, "P/NewF"));
                const auto record = recordAfterSave(vbase, v, e);
                assert(recorded(record, 8) && recorded(record, 8)->path == "P/NewF");
                const auto next = plan(after, record);
                for (const auto &n : next.conflicts) {
                    std::cerr << "FAIL (j): after Engine DJ's side, \"" << n.header.reasonText << "\"\n";
                }
                assert(next.conflicts.empty() && next.playlistsToDelete.empty() && next.playlistsToCreate.empty());
            }
        }
        // k: as j, with rekordbox's new folder "P/NewF/C" (id 9) inside the
        //    new folder, holding the new playlist "P/NewF/C/D" (id 10, B).
        //    Both rows name the row about "P/NewF", the one with buttons,
        //    never the refusal in between, and say what each answer to it
        //    means: rekordbox's way, they come at the next sync; Engine's
        //    way, not until "P/NewF" is in Engine. Answered rekordbox's way
        //    and saved, the next analysis creates both.
        {
            World v;
            v.rekordbox = {rb("1", "Music/A.mp3", {{"OldP", 0}}), rb("2", "Music/B.mp3")};
            v.engine = {en("e1", "Music/A.mp3", {{"OldP", 0}}), en("e2", "Music/B.mp3")};
            v.rekordboxPlaylists = {{"P", true, 20}, {"OldP", false, 8}};
            v.enginePlaylists = {{"P", true, 1}, {"OldP", false, 1}};
            const auto vbase = baselineOf(v);
            v.enginePlaylists = {{"OldP", false, 1}};  // Engine DJ deleted P
            v.rekordbox[0].playlists.clear();
            v.rekordbox[1].playlists = {{"P/NewF/C/D", 0}};
            v.rekordboxPlaylists = {
                {"P", true, 20}, {"P/NewF", true, 8}, {"P/NewF/C", true, 9}, {"P/NewF/C/D", false, 10}};
            const auto q = plan(v, vbase);
            const auto rowOf = [&](const std::string &key) -> const EngineUpdateConflict * {
                for (const auto &c : q.conflicts) {
                    if (c.header.key == key) {
                        return &c;
                    }
                }
                return nullptr;
            };
            for (const auto &[key, what] : std::vector<std::pair<std::string, std::string>>{
                     {"playlist:9", "folder"}, {"playlist:10", "playlist"}}) {
                const EngineUpdateConflict *row = rowOf(key);
                assert(row && row->rekordboxChoice.empty() && row->engineChoice.empty());
                std::cout << "  #124 k (" << key << "): " << row->header.reasonText << "\n";
                assert(row->header.reasonText
                       == "this " + what
                           + " waits on the row about \"P/NewF\": answered rekordbox's way, \"P/NewF\" is made by "
                             "that save and this comes at the next sync; answered Engine DJ's way, it does not come "
                             "until \"P/NewF\" is in Engine DJ");
            }
            const auto a = answered(q, "playlist:8", true);
            World after = v;
            apply(after, a);
            after.enginePlaylists.push_back({"P", true, 1});  // the create makes its folder
            const auto next = plan(after, recordAfterSave(vbase, v, a));
            assert(next.conflicts.empty());
            std::set<std::string> made;
            for (const auto &c : next.playlistsToCreate) {
                made.insert(c.path);
            }
            assert((made == std::set<std::string>{"P/NewF/C", "P/NewF/C/D"}));
        }
        std::cout << "an id whose kind changed is never a rename: delete and create, the create alone, or a refusal "
                     "(#124) OK\n";
    }

    // #126: the reuse check where rekordbox's new path pairs before it.
    //   a: Engine already has a playlist at the new path, "T73 New" made on
    //      the player holding E: it is paired with rekordbox's by path, as
    //      a playlist the record does not know (C and D added, E only
    //      Engine's: a conflict), and Engine's "T73 Delete Me" is offered
    //      for deletion under the plan's own key.
    //   b: rekordbox spells the new path twice ("T73 New", ids 2 and 3):
    //      the shared-path conflict as before, and the old playlist's
    //      delete beside it.
    {
        {
            auto [w, base] = issueWorld(false, 1);
            w.engine[4].playlists = {{"T73 New", 0}};
            w.enginePlaylists.push_back({"T73 New", false, 1});
            const auto p = plan(w, base);
            for (const auto &k : p.engineOwnKept) {
                std::cout << "  #126 a: Engine DJ's own " << k.playlistPath << " " << k.header.key << "\n";
            }
            if (p.playlistsToDelete.empty()) {
                std::cerr << "FAIL (a): \"T73 Delete Me\" is not offered for deletion\n";
            }
            assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].path == "T73 Delete Me");
            assert(p.playlistsToDelete[0].header.key == "reused:2:T73 Delete Me");
            assert(p.playlistsToDelete[0].header.checkedByDefault);
            assert(p.playlistsToCreate.empty() && p.playlistsToRename.empty());
            std::multiset<std::string> edits;
            for (const auto &m : p.membership) {
                edits.insert((m.kind == MembershipEdit::Kind::Add ? "+" : "-") + m.playlistPath + ":" + m.pathKey);
            }
            assert((edits == std::multiset<std::string>{"+T73 New:music/c.mp3", "+T73 New:music/d.mp3"}));
            assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "member:2:music/e.mp3");
            assert(p.conflicts[0].header.reason == EngineUpdateReason::NoBaselineEngineMember);
            for (const auto &k : p.engineOwnKept) {
                assert(k.playlistPath != "T73 Delete Me");
            }
            World after = w;
            apply(after, p);
            assert(!hasPlaylist(after, "T73 Delete Me"));
            const auto record = recordAfterSave(base, w, p);
            assert(keysOfTheFileGrammar(record));
            assert(recorded(record, 2) && recorded(record, 2)->path == "T73 New");
            const auto next = plan(after, record);
            assert(next.playlistsToDelete.empty() && next.playlistsToCreate.empty() && next.playlistsToRename.empty());
        }
        {
            auto [w, base] = issueWorld(false, 1);
            w.rekordbox[4].playlists = {{"T73 New", 0}};
            w.rekordboxPlaylists.push_back({"T73 New", false, 3});
            const auto p = plan(w, base);
            if (p.playlistsToDelete.empty()) {
                std::cerr << "FAIL (b): \"T73 Delete Me\" is not offered for deletion\n";
            }
            assert(p.playlistsToDelete.size() == 1 && p.playlistsToDelete[0].path == "T73 Delete Me");
            assert(p.playlistsToDelete[0].header.key == "reused:2:T73 Delete Me");
            assert(p.playlistsToRename.empty() && p.playlistsToCreate.empty());
            assert(p.conflicts.size() == 1 && p.conflicts[0].header.reason == EngineUpdateReason::RekordboxPathShared);
            assert(p.conflicts[0].header.key == "playlist:2");
            for (const auto &k : p.engineOwnKept) {
                assert(k.playlistPath != "T73 Delete Me");
            }
            const auto record = recordAfterSave(base, w, p);
            assert(keysOfTheFileGrammar(record));
        }
        std::cout << "a reused id whose new path Engine DJ already has, or rekordbox spells twice: the old playlist "
                     "offered for deletion (#126) OK\n";
    }

    // No baseline: an Engine-only playlist beside a new rekordbox one,
    // holding the same tracks, may be it renamed. One conflict: rename
    // it, or keep it and create rekordbox's beside it.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}}), rb("2", "Music/B.mp3", {{"New", 1}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}}), en("e2", "Music/B.mp3", {{"Old", 1}})};
        w.rekordboxPlaylists = {{"New", false, 3}};
        w.enginePlaylists = {{"Old", false, 1}};
        w.importKey = {{"e1", 1}, {"e2", 1}};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:3" && c.header.reason == EngineUpdateReason::NoBaselineRenameGuess);
        assert(c.rekordboxSide == "Rename \"Old\" to \"New\" in Engine DJ");
        assert(c.engineSide == "Keep \"Old\" and create \"New\"");
        assert(std::get<PlaylistRename>(c.rekordboxChoice.at(0)).toPath == "New");
        assert(std::get<PlaylistCreate>(c.engineChoice.at(0)).path == "New");
        std::cout << "no baseline: a rename guess is a conflict with two concrete choices OK\n";
    }

    // A track only rekordbox's playlist holds, after that question is
    // answered (#597): offered at the next sync after a rename, put in with
    // the others by the create, and never taken for one Engine took out.
    for (const bool rename : {true, false}) {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}}), rb("2", "Music/B.mp3", {{"New", 1}}),
                       rb("3", "Music/X.mp3", {{"New", 2}}), rb("4", "Music/C.mp3", {{"New", 3}}),
                       rb("5", "Music/D.mp3", {{"New", 4}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 0}}), en("e2", "Music/B.mp3", {{"Old", 1}}),
                    en("e3", "Music/X.mp3"), en("e4", "Music/C.mp3", {{"Old", 2}}),
                    en("e5", "Music/D.mp3", {{"Old", 3}})};
        w.rekordboxPlaylists = {{"New", false, 3}};
        w.enginePlaylists = {{"Old", false, 1}};
        w.importKey = {{"e1", 1}, {"e2", 1}, {"e3", 1}, {"e4", 1}, {"e5", 1}};
        const std::vector<std::string> before = engineOrder(w, "Old");
        const auto all = std::vector<std::string>{"music/a.mp3", "music/b.mp3", "music/x.mp3", "music/c.mp3",
                                                  "music/d.mp3"};

        const auto first = answered(plan(w, std::nullopt), "playlist:3", rename);
        assert(first.conflicts.empty());
        World saved = w;
        apply(saved, first);
        const auto record = recordAfterSave(RekordboxBaseline{}, w, first);
        const auto next = plan(saved, record);
        for (const auto &kept : next.engineOwnKept) {
            if (kept.playlistPath == "New") {
                std::cerr << "FAIL (#597, " << (rename ? "rename" : "create") << "): " << kept.header.key << " \""
                          << kept.header.reasonText << "\"\n";
            }
            assert(kept.playlistPath != "New");
        }
        assert(next.conflicts.empty());
        if (!rename) {
            assert(engineOrder(saved, "New") == all && engineOrder(saved, "Old") == before);
            assert(next.membership.empty());
            continue;
        }
        assert(engineOrder(saved, "New") == before);
        assert(next.membership.size() == 1);
        const MembershipEdit &add = next.membership[0];
        assert(add.header.key == memberItemKey(3, "music/x.mp3") && add.kind == MembershipEdit::Kind::Add);
        assert(add.header.checkedByDefault && add.header.reason == EngineUpdateReason::RekordboxAdded);
        apply(saved, next);
        assert(engineOrder(saved, "New") == all);
        const auto last = plan(saved, recordAfterSave(record, saved, next));
        assert(last.membership.empty() && last.conflicts.empty());
    }
    std::cout << "a track only rekordbox has in a playlist that may be renamed is not lost by the answer (#597) OK\n";

    // Nor another order there (#570): no record says whose it is, so it is
    // offered after the rename, unticked, until it is ticked and saved.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"New", 0}}), rb("2", "Music/B.mp3", {{"New", 1}}),
                       rb("3", "Music/C.mp3", {{"New", 2}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Old", 2}}), en("e2", "Music/B.mp3", {{"Old", 0}}),
                    en("e3", "Music/C.mp3", {{"Old", 1}})};
        w.rekordboxPlaylists = {{"New", false, 3}};
        w.enginePlaylists = {{"Old", false, 1}};
        w.importKey = {{"e1", 1}, {"e2", 1}, {"e3", 1}};
        const auto asked = plan(w, std::nullopt);
        const auto first = answered(asked, "playlist:3", true);
        World saved = w;
        apply(saved, first);
        auto record = recordAfterSave(RekordboxBaseline{}, w, first);
        settleLeftOpen(record, nullptr, askedWithoutRecord(asked), {"playlist:3"}, {}, {});
        for (int sync = 0; sync < 2; ++sync) {
            const auto next = plan(saved, record);
            for (const auto &kept : next.engineOwnKept) {
                std::cerr << "FAIL (#570, order after a rename): " << kept.header.key << " \"" << kept.header.reasonText
                          << "\"\n";
            }
            assert(next.engineOwnKept.empty() && next.conflicts.empty() && !next.membership.empty());
            for (const auto &edit : next.membership) {
                assert(edit.header.key == orderItemKey(3) && !edit.header.checkedByDefault);
                assert(edit.header.reason == EngineUpdateReason::NoBaselineOrder);
            }
            // Saved beside something else: as open as before.
            auto again = recordAfterSave(record, saved, next);
            settleLeftOpen(again, &record, askedWithoutRecord(next), {}, {}, next.leftOpenSettled);
            record = std::move(again);
        }
        // The same order on both sides asks for nothing beside the rename.
        w.engine[0].playlists = {{"Old", 0}};
        w.engine[1].playlists = {{"Old", 1}};
        w.engine[2].playlists = {{"Old", 2}};
        assert(askedWithoutRecord(plan(w, std::nullopt)) == std::set<std::string>{"playlist:3"});
    }
    std::cout << "another order in a playlist that was renamed is offered, unticked (#570) OK\n";

    // An Engine path two playlists share is a conflict, nothing edited.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Dup", 0}})};
        w.engine = {en("e1", "Music/A.mp3")};
        w.rekordboxPlaylists = {{"Dup", false, 7}};
        w.enginePlaylists = {{"Dup", false, 2}, {"Dup", false, 2}};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:7" && c.header.conflict);
        assert(c.header.reason == EngineUpdateReason::EnginePathAmbiguous);
        assert(c.header.reasonText == "Engine DJ has 2 playlists at \"Dup\": rename one in Engine DJ first");
        assert(c.rekordboxChoice.empty() && c.engineChoice.empty());
        // A refusal has no buttons: its reason says what to do.
        assert(c.rekordboxSide.empty() && c.engineSide.empty());
        assert(p.membership.empty() && p.playlistsToCreate.empty() && p.engineOwnKept.empty());
        std::cout << "ambiguous Engine DJ path conflict OK\n";
    }

    // What is in a refused playlist, or a member no row can place, stays
    // out of the record of a save that syncs something else (#457): with
    // the obstacle gone it is offered.
    {
        World old;
        old.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}), rb("3", "Music/C.mp3")};
        old.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}), en("e3", "Music/C.mp3")};
        old.rekordboxPlaylists = {{"P", false, 1}};
        old.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(old);
        World clear = old;  // rekordbox took B out, put C in and rated it
        clear.rekordbox = {rb("1", "Music/A.mp3", {{"P", 1}}), rb("2", "Music/B.mp3"),
                           rb("3", "Music/C.mp3", {{"P", 0}}, 80)};
        clear.rekordbox[2].comment = "new";
        clear.rekordbox[2].cues = {hot(1, 1000.0)};
        const auto keysOf = [](const EngineUpdateProposal &p) {
            std::set<std::string> keys;
            for (const auto &edit : p.membership) {
                keys.insert(edit.header.key);
            }
            for (const auto &edit : p.metadataToEngine) {
                keys.insert(edit.header.key);
            }
            for (const auto &edit : p.cuesToEngine) {
                for (const auto &item : edit.header.cueItems) {
                    keys.insert(item.key);
                }
            }
            return keys;
        };
        const auto offered = keysOf(plan(clear, base));
        const std::set<std::string> all{"member:1:music/b.mp3", "member:1:music/c.mp3", "rating:music/c.mp3",
                                        "comment:music/c.mp3", cueItemKey("music/c.mp3", hot(1, 1000.0))};
        assert(offered == all);
        const auto comesBack = [&](const World &refused, const char *name) {
            const auto p = plan(refused, base);
            assert(!p.declinedSuppressed.empty() && p.declinedBefore == 0 && "refused, not declined");
            const auto done = keysOf(p);
            const auto next = keysOf(plan(clear, recordAfterSave(base, refused, p)));
            for (const auto &key : all) {
                if (!done.count(key) && !next.count(key)) {
                    std::cerr << "FAIL: " << name << ": " << key << " is never offered\n";
                }
                assert(done.count(key) || next.count(key));
            }
        };
        World refused = clear;
        refused.enginePlaylists = {{"P", false, 2}, {"P", false, 2}};
        comesBack(refused, "two playlists at the path");
        refused = clear;
        refused.engine.push_back(en("e4", "music/c.mp3"));
        comesBack(refused, "two rows of the track put in");
        refused = clear;
        refused.engine.push_back(en("e4", "music/b.mp3"));
        comesBack(refused, "two rows of the track taken out");
        // Two of rekordbox's at the path too: each of them waits.
        World pair = clear;
        pair.rekordbox[2].playlists.push_back({"P", 1, 2});
        pair.rekordbox[2].playlists[0].playlistId = 1;
        pair.rekordbox[0].playlists = {{"P", 1, 1}, {"P", 0, 2}};
        pair.rekordboxPlaylists = {{"P", false, 1}, {"P", false, 2}};
        pair.enginePlaylists = {{"P", false, 2}, {"P", false, 2}};
        auto two = base;
        two.playlists.push_back(two.playlists[0]);
        two.playlists.back().id = 2;
        two.playlists.back().members = {"music/a.mp3"};
        const auto waits = recordAfterSave(two, pair, plan(pair, two));
        assert(recorded(waits, 1)->members == recorded(two, 1)->members);
        assert(recorded(waits, 2)->members == recorded(two, 2)->members);
        // A file rekordbox lists and the stick has not got yet.
        World later = clear;
        later.rekordbox.push_back(rb("5", "Music/Late.mp3", {{"P", 2}}));
        refused = later;
        refused.missingFiles = {"Music/Late.mp3"};
        const auto record = recordAfterSave(base, refused, plan(refused, base));
        assert(keysOf(plan(later, record)).count("member:1:music/late.mp3") == 1 && "in its playlist once it is there");
        std::cout << "a refused change stays out of the record OK\n";
    }

    // Two rekordbox playlists spelled "Playlist" at the top level (ids 4
    // and 14), Engine has none there, no baseline: one conflict for the
    // path, keyed by the lowest id, and nothing else planned for it.
    // rekordbox's choice is one playlist holding the union, list 4 first.
    const auto sharedWorld = [] {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Playlist", 0, 4}}),
                       rb("2", "Music/B.mp3", {{"Playlist", 1, 4}, {"Playlist", 1, 14}}),
                       rb("3", "Music/C.mp3", {{"Playlist", 0, 14}}), rb("4", "Music/D.mp3", {{"Playlist", 2, 14}}),
                       rb("5", "Music/E.mp3")};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3"), en("e3", "Music/C.mp3"),
                    en("e4", "Music/D.mp3"), en("e5", "Music/E.mp3")};
        w.rekordboxPlaylists = {{"Playlist", false, 4}, {"Playlist", false, 14}};
        return w;
    };
    const std::string sharedText =
        "rekordbox has 2 playlists spelled \"Playlist\" here; Engine DJ can hold one at this path";
    {
        const World w = sharedWorld();
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:4" && c.header.conflict && !c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::RekordboxPathShared);
        assert(c.header.reasonText == sharedText);
        assert(c.rekordboxSide == "Create one Engine DJ playlist \"Playlist\" holding all 2 of them");
        assert(c.engineSide == "Leave Engine DJ without \"Playlist\"");
        assert(c.engineChoice.empty());
        assert(c.rekordboxChoice.size() == 5);
        const auto &create = std::get<PlaylistCreate>(c.rekordboxChoice[0]);
        assert(create.path == "Playlist" && create.pdbId == 4 && !create.folder);
        const Deps unionOrder = {"music/a.mp3", "music/b.mp3", "music/c.mp3", "music/d.mp3"};
        std::string after;
        for (std::size_t i = 0; i < unionOrder.size(); ++i) {
            const auto &add = std::get<MembershipEdit>(c.rekordboxChoice[i + 1]);
            assert(add.kind == MembershipEdit::Kind::Add && add.playlistPath == "Playlist");
            assert(add.pathKey == unionOrder[i] && add.afterPathKey == after);
            assert(add.header.key == "member:4:" + unionOrder[i]);
            after = add.pathKey;
        }
        assert(p.playlistsToCreate.empty() && p.membership.empty() && p.playlistsToDelete.empty());
        assert(p.playlistsToRename.empty() && p.engineOwnKept.empty());
        World after_ = w;
        apply(after_, p, true);
        assert(engineOrder(after_, "Playlist") == unionOrder);
        std::cout << "two rekordbox playlists at one path, one conflict OK\n";
    }

    // A track left out at an earlier sync is no place to go after: the next
    // one goes where that would have gone (#503).
    {
        World w;
        w.rekordboxPlaylists = {{"P", false, 4}};
        w.enginePlaylists = {{"P", false, 1}};
        w.rekordbox = {rb("1", "Music/X.mp3", {{"P", 0}}), rb("2", "Music/Y.mp3", {{"P", 1}}), rb("3", "Music/D.mp3"),
                       rb("4", "Music/E.mp3"), rb("5", "Music/N.mp3"), rb("6", "Music/M.mp3")};
        w.engine = {en("e1", "Music/X.mp3", {{"P", 0}}), en("e2", "Music/Y.mp3", {{"P", 1}}), en("e3", "Music/D.mp3"),
                    en("e4", "Music/E.mp3"), en("e5", "Music/N.mp3"), en("e6", "Music/M.mp3")};
        auto base = baselineOf(w);
        // rekordbox now: D, E, N, X, Y, M.
        const std::vector<std::size_t> order = {2, 3, 4, 0, 1, 5};
        for (std::size_t i = 0; i < order.size(); ++i) {
            w.rekordbox[order[i]].playlists = {{"P", static_cast<int>(i)}};
        }
        const auto all = plan(w, base);
        assert(all.membership.size() == 4);
        for (const auto &edit : all.membership) {
            if (edit.pathKey == "music/d.mp3" || edit.pathKey == "music/e.mp3") {
                base.declined[edit.header.key] = edit.header.rekordboxState;
            }
        }
        const auto p = plan(w, base);
        assert(p.membership.size() == 2);
        assert(p.membership[0].pathKey == "music/n.mp3" && p.membership[0].afterPathKey.empty());
        assert(p.membership[1].pathKey == "music/m.mp3" && p.membership[1].afterPathKey == "music/y.mp3");
        World after = w;
        apply(after, p, true);
        assert(engineOrder(after, "P") == (Deps{"music/n.mp3", "music/x.mp3", "music/y.mp3", "music/m.mp3"}));

        // The steps by themselves: a move left out leaves its track where it
        // is, and two that name each other end.
        PlacesLeftOut leftOut;
        MembershipEdit a, b, c;
        a.playlistPath = b.playlistPath = c.playlistPath = "P";
        a.pathKey = "a";
        b.pathKey = "b";
        c.pathKey = "c";
        b.afterPathKey = "a";
        c.afterPathKey = "b";
        leftOut.leaveOut(b);
        assert(leftOut.placeAfter(c) == "a");
        leftOut.leaveOut(a);
        assert(leftOut.placeAfter(c).empty());
        leftOut.keep(b);
        assert(leftOut.placeAfter(c) == "b" && "b stays in Engine's playlist");
        PlacesLeftOut round;
        a.afterPathKey = "b";
        round.leaveOut(a);
        round.leaveOut(b);
        (void)round.placeAfter(c);
        c.playlistPath = "Q";
        assert(leftOut.placeAfter(c) == "b" && round.placeAfter(c) == "b" && "another playlist's do not count");
        std::cout << "a track left out is no place to go after OK\n";
    }

    // The same with an Engine "Playlist" (E, B): still one conflict, no
    // adds planned for it; the choice adds the union around what Engine
    // holds.
    {
        World w = sharedWorld();
        w.engine[4].playlists = {{"Playlist", 0}};
        w.engine[1].playlists = {{"Playlist", 1}};
        w.enginePlaylists = {{"Playlist", false, 1}};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:4" && c.header.reason == EngineUpdateReason::RekordboxPathShared);
        assert(c.header.reasonText == sharedText);
        assert(c.rekordboxSide == "Add the tracks of all 2 of them to Engine DJ's \"Playlist\"");
        assert(c.engineSide == "Leave Engine DJ's \"Playlist\" as it is");
        assert(c.rekordboxChoice.size() == 3);
        const auto &a = std::get<MembershipEdit>(c.rekordboxChoice[0]);
        const auto &cc = std::get<MembershipEdit>(c.rekordboxChoice[1]);
        const auto &d = std::get<MembershipEdit>(c.rekordboxChoice[2]);
        assert(a.pathKey == "music/a.mp3" && a.afterPathKey.empty());
        assert(cc.pathKey == "music/c.mp3" && cc.afterPathKey == "music/b.mp3");
        assert(d.pathKey == "music/d.mp3" && d.afterPathKey == "music/c.mp3");
        assert(p.playlistsToCreate.empty() && p.membership.empty() && p.engineOwnKept.empty());
        World after = w;
        apply(after, p, true);
        assert((engineOrder(after, "Playlist")
                == Deps{"music/a.mp3", "music/e.mp3", "music/b.mp3", "music/c.mp3", "music/d.mp3"}));
        std::cout << "two rekordbox playlists at one Engine DJ path, one conflict OK\n";
    }

    // A baseline that knows id 4 as Engine's "Playlist": id 4 is planned
    // as any playlist (E added), id 14 alone is the conflict, its choice
    // after what id 4 puts there.
    {
        World w = sharedWorld();
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Playlist", 0, 4}}), rb("2", "Music/B.mp3", {{"Playlist", 1, 4}}),
                       rb("3", "Music/C.mp3"), rb("4", "Music/D.mp3"), rb("5", "Music/E.mp3")};
        w.engine[0].playlists = {{"Playlist", 0}};
        w.engine[1].playlists = {{"Playlist", 1}};
        w.rekordboxPlaylists = {{"Playlist", false, 4}};
        w.enginePlaylists = {{"Playlist", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Playlist", 0, 4}}), rb("2", "Music/B.mp3", {{"Playlist", 1, 4}}),
                       rb("3", "Music/C.mp3", {{"Playlist", 0, 14}}), rb("4", "Music/D.mp3", {{"Playlist", 1, 14}}),
                       rb("5", "Music/E.mp3", {{"Playlist", 2, 4}})};
        w.rekordboxPlaylists = {{"Playlist", false, 4}, {"Playlist", false, 14}};
        const auto p = plan(w, base);
        assert(p.membership.size() == 1);
        const auto &e = p.membership[0];
        assert(e.kind == MembershipEdit::Kind::Add && e.header.key == "member:4:music/e.mp3");
        assert(e.afterPathKey == "music/b.mp3" && e.header.reason == EngineUpdateReason::RekordboxAdded);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:14" && c.header.reason == EngineUpdateReason::RekordboxPathShared);
        assert(c.header.reasonText == sharedText);
        assert(c.rekordboxChoice.size() == 2);
        const auto &cc = std::get<MembershipEdit>(c.rekordboxChoice[0]);
        const auto &d = std::get<MembershipEdit>(c.rekordboxChoice[1]);
        assert(cc.pathKey == "music/c.mp3" && cc.afterPathKey == "music/e.mp3" && cc.header.key == "member:14:music/c.mp3");
        assert(d.pathKey == "music/d.mp3" && d.afterPathKey == "music/c.mp3");
        assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.engineOwnKept.empty());
        std::cout << "two rekordbox playlists at one path, the baseline pairs one OK\n";
    }

    // A rename onto a path a sibling already spells: the same conflict,
    // no rename, and Engine's playlist at the old path is not "Engine's
    // own".
    {
        World w = sharedWorld();
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Playlist", 0, 4}}), rb("2", "Music/B.mp3"),
                       rb("3", "Music/C.mp3", {{"Other", 0, 14}}), rb("4", "Music/D.mp3"), rb("5", "Music/E.mp3")};
        w.engine[0].playlists = {{"Playlist", 0}};
        w.engine[2].playlists = {{"Other", 0}};
        w.rekordboxPlaylists = {{"Playlist", false, 4}, {"Other", false, 14}};
        w.enginePlaylists = {{"Playlist", false, 1}, {"Other", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox[2].playlists = {{"Playlist", 0, 14}};
        w.rekordboxPlaylists = {{"Playlist", false, 4}, {"Playlist", false, 14}};
        const auto p = plan(w, base);
        assert(p.playlistsToRename.empty() && p.playlistsToCreate.empty() && p.membership.empty());
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "playlist:14" && c.header.reason == EngineUpdateReason::RekordboxPathShared);
        assert(c.header.reasonText == sharedText);
        assert(c.rekordboxChoice.size() == 1);
        const auto &cc = std::get<MembershipEdit>(c.rekordboxChoice[0]);
        assert(cc.pathKey == "music/c.mp3" && cc.afterPathKey == "music/a.mp3" && cc.playlistPath == "Playlist");
        assert(p.engineOwnKept.empty() && p.playlistsToDelete.empty());
        std::cout << "rename onto a sibling's path is a conflict OK\n";
    }

    // Declining it keeps it out until one of the member lists changes;
    // what depends on its key goes with it.
    {
        World w = sharedWorld();
        w.rekordboxPlaylists = {};
        for (auto &t : w.rekordbox) {
            t.playlists.clear();
        }
        auto base = baselineOf(w);  // knows the tracks, neither playlist
        w = sharedWorld();
        w.rekordboxPlaylists.push_back({"Playlist/Sub", false, 20, 0, {}, 0, {"Playlist", "Sub"}});
        w.rekordbox[4].playlists = {{"Playlist/Sub", 0, 20}};
        const auto first = plan(w, base);
        assert(first.conflicts.size() == 1 && first.conflicts[0].header.key == "playlist:4");
        // What sits under the path waits for the conflict.
        assert(first.playlistsToCreate.size() == 1 && first.playlistsToCreate[0].path == "Playlist/Sub");
        assert(first.playlistsToCreate[0].header.dependsOn == Deps{"playlist:4"});
        assert(first.membership.size() == 1);
        assert((first.membership[0].header.dependsOn == Deps{"playlist:4", "playlist:20"}));
        base.declined["playlist:4"] = first.conflicts[0].header.rekordboxState;
        const auto second = plan(w, base);
        assert(second.conflicts.empty() && second.playlistsToCreate.empty() && second.membership.empty());
        assert((second.declinedSuppressed
                == Deps{"member:20:music/e.mp3", "playlist:20", "playlist:4"}));
        // List 14 gains E: the conflict is back.
        w.rekordbox[4].playlists.push_back({"Playlist", 3, 14});
        const auto third = plan(w, base);
        assert(third.conflicts.size() == 1 && third.conflicts[0].header.key == "playlist:4");
        assert(third.conflicts[0].header.rekordboxState != first.conflicts[0].header.rekordboxState);
        std::cout << "declined shared path stays out until a list changes OK\n";
    }

    // Two folders spelled "F": one folder, the lowest id, and what each
    // holds under it planned as usual.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"F/X", 0, 7}}), rb("2", "Music/B.mp3", {{"F/Y", 0, 8}})};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3")};
        w.rekordboxPlaylists = {{"F", true, 5}, {"F", true, 6}, {"F/X", false, 7}, {"F/Y", false, 8}};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.empty());
        assert(p.playlistsToCreate.size() == 3);
        assert(p.playlistsToCreate[0].path == "F" && p.playlistsToCreate[0].pdbId == 5);
        assert(p.playlistsToCreate[0].folder);
        assert(p.membership.size() == 2);
        World after = w;
        apply(after, p);
        assert(engineOrder(after, "F/X") == Deps{"music/a.mp3"} && engineOrder(after, "F/Y") == Deps{"music/b.mp3"});
        std::cout << "two rekordbox folders at one path are one folder OK\n";
    }

    // Membership adds keep rekordbox's order through the "after" anchor,
    // the start of the playlist included.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3"), rb("3", "Music/C.mp3", {{"P", 1}}),
                       rb("4", "Music/D.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3"), en("e3", "Music/C.mp3", {{"P", 1}}),
                    en("e4", "Music/D.mp3")};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 1}}), rb("2", "Music/B.mp3", {{"P", 2}}),
                       rb("3", "Music/C.mp3", {{"P", 3}}), rb("4", "Music/D.mp3", {{"P", 0}})};
        const auto p = plan(w, base);
        assert(p.membership.size() == 2);
        const auto &d = p.membership[0];
        assert(d.kind == MembershipEdit::Kind::Add && d.pathKey == "music/d.mp3" && d.afterPathKey.empty());
        assert(d.header.key == "member:1:music/d.mp3" && d.playlistPath == "P" && d.header.checkedByDefault);
        assert(d.header.reason == EngineUpdateReason::RekordboxAdded);
        assert(d.header.reasonText == "rekordbox added this track to \"P\"" + Since);
        assert(d.header.dependsOn.empty());
        const auto &b = p.membership[1];
        assert(b.kind == MembershipEdit::Kind::Add && b.pathKey == "music/b.mp3" && b.afterPathKey == "music/a.mp3");
        assert(p.conflicts.empty());
        World after = w;
        apply(after, p);
        assert((engineOrder(after, "P") == Deps{"music/d.mp3", "music/a.mp3", "music/b.mp3", "music/c.mp3"}));
        assert(plan(after, base).empty());
        std::cout << "membership order with the anchor OK\n";
    }

    // The same members in a new order: the moved entry is removed and
    // added again at its place, one item.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 1}}), rb("2", "Music/B.mp3", {{"P", 2}}),
                       rb("3", "Music/C.mp3", {{"P", 0}})};
        const auto p = plan(w, base);
        assert(p.membership.size() == 2);
        assert(p.membership[0].kind == MembershipEdit::Kind::Remove && p.membership[0].pathKey == "music/c.mp3");
        assert(p.membership[0].track.sourceId == "e3");
        assert(p.membership[1].kind == MembershipEdit::Kind::Add && p.membership[1].pathKey == "music/c.mp3");
        assert(p.membership[1].afterPathKey.empty());
        for (const auto &m : p.membership) {
            assert(m.header.key == "member:1:music/c.mp3" && m.header.checkedByDefault);
            assert(m.header.reason == EngineUpdateReason::RekordboxMoved);
            assert(m.header.reasonText == "rekordbox moved this track within \"P\"" + Since);
        }
        assert(p.conflicts.empty());
        World after = w;
        apply(after, p);
        assert((engineOrder(after, "P") == Deps{"music/c.mp3", "music/a.mp3", "music/b.mp3"}));
        assert(plan(after, base).empty());

        // Without a baseline the same reorder is no conflict: the order
        // is rekordbox's to decide, every move under the playlist's
        // order item, checked.
        const auto q = plan(w, std::nullopt);
        assert(q.conflicts.empty() && q.membership.size() == 2);
        for (const auto &m : q.membership) {
            assert(m.header.key == "order:1" && m.header.checkedByDefault && !m.header.conflict);
            assert(m.header.reason == EngineUpdateReason::NoBaselineOrder);
            assert(!m.bothOrders.empty() && m.bothOrders == q.membership.front().bothOrders && "one order, on every move (#651)");
            assert(m.header.reasonText
                   == "1 track sits at the top in rekordbox and at the bottom in Engine DJ; Engine DJ takes rekordbox's "
                      "order");
        }
        World afterQ = w;
        apply(afterQ, q);
        assert((engineOrder(afterQ, "P") == Deps{"music/c.mp3", "music/a.mp3", "music/b.mp3"}));
        assert(plan(afterQ, std::nullopt).empty());
        std::cout << "same-set reorder OK\n";
    }

    // The order of a playlist both sides hold whole, without a record of
    // it: Engine takes rekordbox's, and the row says where the members
    // that move sit on each side. One run in both, in the middle: by
    // position over the whole playlist. Not one run: how many move.
    {
        const auto world = [](const std::vector<std::string> &rOrder, const std::vector<std::string> &eOrder) {
            World w;
            for (std::size_t i = 0; i < rOrder.size(); ++i) {
                w.rekordbox.push_back(rb(std::to_string(i + 1), "Music/" + rOrder[i] + ".mp3",
                                         {{"P", static_cast<int>(i)}}));
            }
            for (std::size_t i = 0; i < eOrder.size(); ++i) {
                w.engine.push_back(en("e" + std::to_string(i + 1), "Music/" + eOrder[i] + ".mp3",
                                      {{"P", static_cast<int>(i)}}));
            }
            w.rekordboxPlaylists = {{"P", false, 1}};
            w.enginePlaylists = {{"P", false, 1}};
            return w;
        };
        const auto lower = [](const std::vector<std::string> &names) {
            Deps out;
            for (const auto &name : names) {
                out.push_back(lowerKey("music/" + name + ".mp3"));
            }
            return out;
        };
        const auto check = [&](const std::vector<std::string> &rOrder, const std::vector<std::string> &eOrder,
                               std::size_t moves, const std::string &text) {
            const World w = world(rOrder, eOrder);
            const auto p = plan(w, std::nullopt);
            assert(p.conflicts.empty() && p.membership.size() == 2 * moves);
            for (std::size_t i = 0; i < p.membership.size(); ++i) {
                const auto &m = p.membership[i];
                assert(m.kind == (i < moves ? MembershipEdit::Kind::Remove : MembershipEdit::Kind::Add));
                assert(m.header.key == "order:1" && m.header.checkedByDefault && !m.header.conflict);
                assert(m.header.reason == EngineUpdateReason::NoBaselineOrder);
                if (m.header.reasonText != text) {
                    std::cerr << "reason: " << m.header.reasonText << "\n";
                }
                assert(m.header.reasonText == text);
            }
            World after = w;
            apply(after, p);
            assert(engineOrder(after, "P") == lower(rOrder));
            assert(plan(after, std::nullopt).empty());
        };
        check({"A", "B", "X", "Y", "C", "D", "E", "F"}, {"A", "B", "C", "D", "E", "X", "Y", "F"}, 2,
              "2 tracks sit at positions 3 to 4 in rekordbox and 6 to 7 in Engine DJ; Engine DJ takes rekordbox's order");
        check({"A", "X", "B", "C", "D"}, {"A", "B", "C", "D", "X"}, 1,
              "1 track sits at position 2 in rekordbox and at the bottom in Engine DJ; Engine DJ takes rekordbox's order");
        check({"A", "B", "C", "D", "E", "F"}, {"B", "A", "C", "D", "F", "E"}, 2,
              "The two orders differ (2 tracks move); Engine DJ takes rekordbox's order");
        std::cout << "a whole order without a record: where the moves sit OK\n";
    }

    // Members both sides hold that the record lacks, in another place on
    // each side, the recorded members in the recorded order on both: no
    // record says where they belong, and rekordbox decides the order.
    // (WS_NEW's "Spacy Techno": 29 tracks at the top in rekordbox, at the
    // bottom in Engine, none of them in the record.)
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 2}}), rb("2", "Music/B.mp3", {{"P", 3}}),
                       rb("3", "Music/C.mp3", {{"P", 4}}), rb("4", "Music/X.mp3", {{"P", 0}}),
                       rb("5", "Music/Y.mp3", {{"P", 1}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}}), en("e4", "Music/X.mp3", {{"P", 3}}),
                    en("e5", "Music/Y.mp3", {{"P", 4}})};
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.membership.size() == 4);
        // The removes, then the adds in rekordbox's order, each after the
        // member before it, all under the playlist's order item.
        for (std::size_t i = 0; i < 4; ++i) {
            const auto &m = p.membership[i];
            assert(m.kind == (i < 2 ? MembershipEdit::Kind::Remove : MembershipEdit::Kind::Add));
            assert(m.header.key == "order:1" && m.playlistPath == "P");
            assert(m.header.checkedByDefault && !m.header.conflict);
            assert(m.header.reason == EngineUpdateReason::NoBaselineOrder);
            assert(m.header.reasonText
                   == "2 tracks sit at the top in rekordbox and at the bottom in Engine DJ; Engine DJ takes rekordbox's "
                      "order");
            assert(m.header.dependsOn.empty());
        }
        assert(p.membership[2].pathKey == "music/x.mp3" && p.membership[2].afterPathKey.empty());
        assert(p.membership[3].pathKey == "music/y.mp3" && p.membership[3].afterPathKey == "music/x.mp3");
        World after = w;
        apply(after, p);
        assert((engineOrder(after, "P")
                == Deps{"music/x.mp3", "music/y.mp3", "music/a.mp3", "music/b.mp3", "music/c.mp3"}));
        assert(plan(after, nextBaseline(&base, after.rekordbox, after.rekordboxPlaylists, 14205, {"order:1"},
                                        {"order:1"}, {}, stickRelative, lowerKey))
                   .empty());
        std::cout << "members the record lacks, out of place: rekordbox's order OK\n";
    }

    // Both sides changed the order of the recorded members: Engine takes
    // rekordbox's, checked, every move under the playlist's order item;
    // declined, it stays out while rekordbox's order is the one declined.
    // Only Engine changed it: Engine's own, kept, under the same item.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}}), rb("4", "Music/D.mp3", {{"P", 3}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}}), en("e4", "Music/D.mp3", {{"P", 3}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.engine[2].playlists = {{"P", 3}};  // Engine: A B D C
        w.engine[3].playlists = {{"P", 2}};
        const auto own = plan(w, base);
        assert(own.conflicts.empty() && own.membership.empty() && own.engineOwnKept.size() == 1);
        assert(own.engineOwnKept[0].header.key == "order:1");
        assert(own.engineOwnKept[0].header.reasonText
               == "Engine DJ changed the order of \"P\" after Seabass last recorded the stick");

        w.rekordbox[0].playlists = {{"P", 1}};  // rekordbox: B A C D
        w.rekordbox[1].playlists = {{"P", 0}};
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.engineOwnKept.empty() && p.membership.size() == 4);
        for (const auto &m : p.membership) {
            assert(m.header.key == "order:1" && m.header.checkedByDefault && !m.header.conflict);
            assert(m.header.reason == EngineUpdateReason::BothChanged);
            assert(m.header.reasonText == "The two orders differ (2 tracks move); Engine DJ takes rekordbox's order");
            assert(m.header.rekordboxState == p.membership[0].header.rekordboxState);
        }
        World after = w;
        apply(after, p);
        assert((engineOrder(after, "P") == Deps{"music/b.mp3", "music/a.mp3", "music/c.mp3", "music/d.mp3"}));
        assert(plan(after, nextBaseline(&base, after.rekordbox, after.rekordboxPlaylists, 14205, {"order:1"},
                                        {"order:1"}, {}, stickRelative, lowerKey))
                   .empty());

        // Declined: the record keeps its order, and the order stays out
        // while rekordbox's is the one declined.
        const auto declined = nextBaseline(&base, w.rekordbox, w.rekordboxPlaylists, 14205, {"order:1"}, {},
                                           {{"order:1", p.membership[0].header.rekordboxState}}, stickRelative,
                                           lowerKey);
        assert((declined.findPlaylist(1)->members
                == std::vector<std::string>{"music/a.mp3", "music/b.mp3", "music/c.mp3", "music/d.mp3"}));
        const auto again = plan(w, declined);
        assert(again.membership.empty() && again.conflicts.empty());
        assert(std::count(again.declinedSuppressed.begin(), again.declinedSuppressed.end(), "order:1") == 1);
        std::cout << "both sides changed the order: rekordbox's, one item OK\n";
    }

    // Seabass's moves over the player's own order (#468): two saves move a
    // track each in both libraries, and the record takes only the moves.
    // Sync then keeps Engine's order as its own. A later rekordbox reorder
    // was made without those moves, so taking it would undo them: asked and
    // never ticked (#571), unlike the reorder without the saves above.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}}), rb("4", "Music/D.mp3", {{"P", 3}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}}), en("e4", "Music/D.mp3", {{"P", 3}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        auto record = baselineOf(w);
        // Tracks by index into the list, 0 = A ... 3 = D, in their new order.
        const auto rekordboxAs = [&](const std::vector<int> &order) {
            for (int at = 0; at < int(order.size()); ++at) {
                w.rekordbox[order[at]].playlists = {{"P", at}};
            }
        };
        const auto engineAs = [&](const std::vector<int> &order) {
            for (int at = 0; at < int(order.size()); ++at) {
                w.engine[order[at]].playlists = {{"P", at}};
            }
        };
        const auto engineAfter = [&]() {
            EngineAfterSave out;
            for (const auto &track : record.tracks) {
                out.tracks[track.pathKey] = {track.rating, track.comment, 1};
            }
            out.playlists["P"] = {false, 1, engineOrder(w, "P"), {}, false};
            return out;
        };
        const auto keys = [](const std::vector<std::string> &names) {
            std::vector<std::string> out;
            for (const auto &name : names) {
                out.push_back("music/" + name + ".mp3");
            }
            return out;
        };
        engineAs({2, 0, 1, 3});  // the player: C A B D

        // Save 1: D to after A in both.
        auto before = baselineOf(w);
        rekordboxAs({0, 3, 1, 2});
        engineAs({2, 0, 3, 1});
        adoptAgreed(record, before, baselineOf(w), engineAfter());
        assert(record.findPlaylist(1)->members == keys({"a", "d", "b", "c"}));
        // Save 2: A to after B in both.
        before = baselineOf(w);
        rekordboxAs({1, 0, 3, 2});
        engineAs({2, 1, 0, 3});
        adoptAgreed(record, before, baselineOf(w), engineAfter());
        assert(record.findPlaylist(1)->members == keys({"b", "a", "d", "c"}));

        // Sync: Engine's order is its own, kept.
        const auto sync = plan(w, record);
        assert(sync.conflicts.empty() && sync.membership.empty() && sync.engineOwnKept.size() == 1);
        assert(sync.engineOwnKept[0].header.key == "order:1");
        const auto synced = nextBaseline(&record, w.rekordbox, w.rekordboxPlaylists, 14205, {"order:1"}, {}, {},
                                         stickRelative, lowerKey);
        assert(engineOrder(w, "P") == keys({"c", "b", "a", "d"}));

        // rekordbox reorders its own list, where D and A never moved.
        rekordboxAs({0, 1, 3, 2});  // A B D C
        const auto p = plan(w, synced);
        assert(p.membership.empty() && p.engineOwnKept.empty() && p.conflicts.size() == 1);
        const EngineUpdateConflict &question = p.conflicts[0];
        assert(question.header.key == "order:1" && question.header.conflict && !question.header.checkedByDefault);
        assert(question.header.reason == EngineUpdateReason::BothChanged);
        assert(question.header.reasonText == "The order of \"P\" was changed in Seabass and in rekordbox");

        // Engine's order kept: the moves stay, and it is asked once.
        const auto kept = nextBaseline(&synced, w.rekordbox, w.rekordboxPlaylists, 15132, {"order:1"}, {},
                                       {{"order:1", question.header.rekordboxState}}, stickRelative, lowerKey);
        const auto again = plan(w, kept);
        assert(again.conflicts.empty() && again.membership.empty());

        // rekordbox's order taken: Engine has it, and both are level.
        World after = w;
        apply(after, p, true);
        assert(engineOrder(after, "P") == keys({"a", "b", "d", "c"}));
        assert(plan(after, nextBaseline(&synced, after.rekordbox, after.rekordboxPlaylists, 15132, {"order:1"},
                                        {"order:1"}, {}, stickRelative, lowerKey))
                   .empty());
        std::cout << "two saves over the player's order, a sync, then a rekordbox reorder: asked OK\n";
    }

    // A new track's membership depends on the track's add, a new
    // playlist's on its create.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/N.mp3", {{"P", 1}, {"Q", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}, {"Q", false, 2}};
        w.enginePlaylists = {{"P", false, 1}};
        w.importKey = {{"e1", 14204}};
        const auto p = plan(w, std::nullopt);
        assert(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].header.key == "track:music/n.mp3");
        assert(p.playlistsToCreate.size() == 1);
        assert(p.playlistsToCreate[0].header.key == "playlist:2" && p.playlistsToCreate[0].path == "Q");
        assert(p.playlistsToCreate[0].header.reasonText
               == "No earlier record of this stick: rekordbox has this playlist and Engine DJ does not");
        assert(p.membership.size() == 2);
        assert(p.membership[0].playlistPath == "P" && p.membership[0].afterPathKey == "music/a.mp3");
        assert((p.membership[0].header.dependsOn == Deps{"track:music/n.mp3"}));
        assert(p.membership[0].header.reasonText
               == "No earlier record of this playlist: rekordbox's \"P\" holds this track and Engine DJ's does not");
        assert(p.membership[1].playlistPath == "Q" && p.membership[1].afterPathKey.empty());
        assert((p.membership[1].header.dependsOn == Deps{"playlist:2", "track:music/n.mp3"}));
        World after = w;
        apply(after, p);
        assert(plan(after, std::nullopt).empty());
        std::cout << "new track's membership depends on its add OK\n";
    }

    // Ratings: B equals E and R differs goes to Engine; B equals R is
    // Engine's own; all three differ is a conflict.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 3), rb("2", "Music/B.mp3", {}, 3), rb("3", "Music/C.mp3", {}, 3)};
        w.engine = {en("e1", "Music/A.mp3", {}, 3), en("e2", "Music/B.mp3", {}, 3), en("e3", "Music/C.mp3", {}, 3)};
        const auto base = baselineOf(w);
        w.rekordbox[0].rating = 5;  // rekordbox changed A
        w.engine[1].rating = 4;     // Engine changed B
        w.rekordbox[2].rating = 5;  // both changed C
        w.engine[2].rating = 2;
        const auto p = plan(w, base);
        assert(p.metadataToEngine.size() == 1);
        const auto &m = p.metadataToEngine[0];
        assert(m.header.key == "rating:music/a.mp3" && m.header.checkedByDefault);
        assert(m.field == MetadataEdit::Field::Rating && m.direction == MetadataEdit::Direction::ToEngine);
        assert(m.rating == 5 && m.engine.sourceId == "e1");
        assert(m.header.reason == EngineUpdateReason::RekordboxChanged);
        assert(m.header.reasonText == "rekordbox changed the rating from 3 stars to 5 stars" + Since);
        assert(p.engineOwnKept.size() == 1 && p.engineOwnKept[0].header.key == "rating:music/b.mp3");
        assert(p.engineOwnKept[0].header.reasonText
               == "Engine DJ changed the rating from 3 stars to 4 stars after Seabass last recorded the stick");
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "rating:music/c.mp3");
        assert(p.conflicts[0].header.reason == EngineUpdateReason::BothChanged);
        assert(p.conflicts[0].header.reasonText
               == "Both sides changed the rating since they were last the same (rekordbox 5 stars, Engine DJ "
                  "2 stars, recorded 3 stars)");
        assert(p.conflicts[0].rekordboxSide == "Set the rating in Engine DJ to 5 stars (rekordbox's)");
        assert(p.conflicts[0].engineSide == "Keep Engine DJ's 2 stars");
        World after = w;
        apply(after, p, true);
        assert(after.engine[0].rating == 5 && after.engine[2].rating == 5 && after.engine[1].rating == 4);
        assert(plan(after, base).empty());
        std::cout << "rating change to Engine DJ, Engine DJ's own, both changed OK\n";
    }

    // No baseline: differing ratings are a conflict.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 5)};
        w.engine = {en("e1", "Music/A.mp3", {}, 3)};
        const auto p = plan(w, std::nullopt);
        assert(p.metadataToEngine.empty() && p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "rating:music/a.mp3" && c.header.conflict && !c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::NoBaselineValuesDiffer);
        assert(c.header.reasonText
               == "Ratings differ (rekordbox 5 stars, Engine DJ 3 stars) and no earlier record says which side changed");
        assert(c.rekordboxSide == "Set the rating in Engine DJ to 5 stars (rekordbox's)" && c.engineSide == "Keep Engine DJ's 3 stars");
        assert(std::get<MetadataEdit>(c.rekordboxChoice[0]).rating == 5 && c.engineChoice.empty());
        std::cout << "rating conflict without a baseline OK\n";
    }

    // B equals E, R lacks a rating B holds: Seabass's goes back onto
    // rekordbox, rekordbox's own removal goes to Engine, unknown asks.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 4), rb("2", "Music/B.mp3", {}, 4), rb("3", "Music/C.mp3", {}, 4)};
        w.engine = {en("e1", "Music/A.mp3", {}, 4), en("e2", "Music/B.mp3", {}, 4), en("e3", "Music/C.mp3", {}, 4)};
        auto base = baselineOf(w);
        base.tracks[0].ratingOrigin = ValueOrigin::Seabass;
        base.tracks[1].ratingOrigin = ValueOrigin::Rekordbox;
        base.tracks[2].ratingOrigin = ValueOrigin::Unknown;
        for (auto &t : w.rekordbox) {
            t.rating = std::nullopt;
        }
        const auto p = plan(w, base);
        assert(p.restoresToRekordbox.size() == 1);
        const auto &r = p.restoresToRekordbox[0];
        assert(r.header.key == "rating:music/a.mp3" && r.header.checkedByDefault);
        assert(r.direction == MetadataEdit::Direction::ToRekordbox && r.rating == 4 && r.rekordbox.sourceId == "1");
        assert(r.header.reason == EngineUpdateReason::ExportDropped);
        assert(r.header.reasonText == "rekordbox's export dropped the rating Seabass had written (4 stars); it goes back");
        assert(r.restoresSeabassWrite && "Seabass's own write goes back");
        assert(p.metadataToEngine.size() == 1 && p.metadataToEngine[0].header.key == "rating:music/b.mp3");
        assert(!p.metadataToEngine[0].rating);
        assert(p.metadataToEngine[0].header.reasonText == "rekordbox cleared the rating (4 stars)" + Since);
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "rating:music/c.mp3");
        assert(p.conflicts[0].header.reason == EngineUpdateReason::OriginUnknown);
        assert(p.conflicts[0].rekordboxSide == "Clear the rating in Engine DJ (rekordbox has none)");
        assert(p.conflicts[0].engineSide == "Keep Engine DJ's 4 stars and write the rating back onto rekordbox");
        const auto &back = std::get<MetadataEdit>(p.conflicts[0].engineChoice[0]);
        assert(back.direction == MetadataEdit::Direction::ToRekordbox && back.rating == 4);
        assert(!back.restoresSeabassWrite && "nothing recorded Seabass wrote it: Engine DJ's value over rekordbox's");
        World after = w;
        apply(after, p);
        assert(after.rekordbox[0].rating == 4 && !after.engine[1].rating);
        std::cout << "rating restore onto rekordbox OK\n";
    }

    // A rating Seabass wrote that rekordbox now has otherwise, Engine still
    // with Seabass's: rekordbox's export writes master.db's ratings, which
    // never saw Seabass's, so nothing says whether rekordbox changed it or
    // the export brought back the old one. It asks; the Engine side puts
    // Seabass's back, and says so. rekordbox's own rating changed still
    // goes to Engine without a question.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 4), rb("2", "Music/B.mp3", {}, 4)};
        w.engine = {en("e1", "Music/A.mp3", {}, 4), en("e2", "Music/B.mp3", {}, 4)};
        auto base = baselineOf(w);
        base.tracks[0].ratingOrigin = ValueOrigin::Seabass;
        base.tracks[1].ratingOrigin = ValueOrigin::Rekordbox;
        w.rekordbox[0].rating = 2;
        w.rekordbox[1].rating = 2;
        const auto p = plan(w, base);
        assert(p.metadataToEngine.size() == 1 && p.metadataToEngine[0].header.key == "rating:music/b.mp3");
        assert(p.metadataToEngine[0].header.reason == EngineUpdateReason::RekordboxChanged);
        assert(p.restoresToRekordbox.empty());
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "rating:music/a.mp3" && c.header.conflict && !c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::OriginUnknown);
        assert(c.header.reasonText
               == "rekordbox has 2 stars where Seabass wrote 4 stars, which Engine DJ still has: nothing recorded "
                  "whether rekordbox changed it or an export brought back an older one");
        assert(std::get<MetadataEdit>(c.rekordboxChoice[0]).rating == 2);
        assert(c.engineSide == "Keep Engine DJ's 4 stars and write the rating back onto rekordbox");
        const auto &back = std::get<MetadataEdit>(c.engineChoice[0]);
        assert(back.direction == MetadataEdit::Direction::ToRekordbox && back.rating == 4);
        assert(back.restoresSeabassWrite && "the record says Seabass wrote it");
        std::cout << "a rating Seabass wrote and rekordbox changed asks OK\n";
    }


    // #370: a genre Seabass wrote into every library (a Browse edit) leaves
    // its mark in the record (seabassGenreMarker under the genre's key). An
    // export that brings rekordbox's old genre back then reads like
    // rekordbox changing it: with the mark the sync asks, unticked; with the
    // mark gone the row is ticked, and shown.
    {
        using GenreKey = std::pair<std::string, std::string>;
        World w;
        w.rekordbox.push_back(rb("1", "Music/A.mp3"));
        w.engine.push_back(en("e1", "Music/A.mp3"));
        w.rekordbox.push_back(rb("2", "Music/B.mp3"));
        w.engine.push_back(en("e2", "Music/B.mp3"));
        // A: written "Deep House" in Seabass, the export brought "House"
        // back. B: rekordbox changed it after Seabass wrote "Disco" long ago
        // and the mark went stale (it names another genre).
        w.rekordbox[0].genre = "House";
        w.engine[0].genre = "Deep House";
        w.rekordbox[1].genre = "Techno";
        w.engine[1].genre = "Disco";
        const std::map<GenreKey, std::string> recorded = {{{"music/a.mp3", "Music/A.mp3"}, "Deep House"},
                                                          {{"music/b.mp3", "Music/B.mp3"}, "Disco"}};
        auto base = baselineOf(w);
        base.declined[genreItemKey("music/a.mp3")] = seabass::domain::seabassGenreMarker("Deep House");
        base.declined[genreItemKey("music/b.mp3")] = seabass::domain::seabassGenreMarker("Funk");
        const auto p = planGenres(w, base, true, recorded);
        const auto conflictOf = [](const EngineUpdateProposal &plan, const std::string &key) {
            const auto it = std::find_if(plan.conflicts.begin(), plan.conflicts.end(),
                                         [&](const EngineUpdateConflict &c) { return c.header.key == key; });
            return it == plan.conflicts.end() ? nullptr : &*it;
        };
        const auto tickedOf = [](const EngineUpdateProposal &plan, const std::string &key) {
            const auto it = std::find_if(plan.metadataToEngine.begin(), plan.metadataToEngine.end(),
                                         [&](const MetadataEdit &m) { return m.header.key == key; });
            return it == plan.metadataToEngine.end() ? nullptr : &*it;
        };
        // (a) Asks, unticked, rekordbox's genre one answer, Engine's the other.
        const auto *a = conflictOf(p, genreItemKey("music/a.mp3"));
        assert(a && !tickedOf(p, genreItemKey("music/a.mp3")) && "the export's genre is asked about, not ticked");
        assert(a->header.reason == EngineUpdateReason::OriginUnknown && !a->header.checkedByDefault);
        assert(a->header.reasonText
               == "rekordbox's genre is not the one Seabass wrote, which Engine DJ still has: rekordbox may have "
                  "changed it, or an export brought back the old one");
        assert(a->rekordboxSide == "Set the genre in Engine DJ to \"House\" (rekordbox's)");
        assert(a->engineSide == "Keep Engine DJ's genre \"Deep House\"");
        assert(std::get<MetadataEdit>(a->rekordboxChoice[0]).genre == "House" && a->engineChoice.empty());
        // A mark of another genre is stale: rekordbox changed it, ticked.
        const auto *b = tickedOf(p, genreItemKey("music/b.mp3"));
        assert(b && b->header.checkedByDefault && b->header.reason == EngineUpdateReason::RekordboxChanged
               && b->genre == "Techno" && !conflictOf(p, genreItemKey("music/b.mp3")));
        // (b) The mark gone, the record in step and the genre recorded: the
        // state after a Seabass 1.0 Sync dropped the mark and a later Sync
        // here recorded the genre again (any 1.0 save alone leaves the
        // record of an unknown author, and that asks). Ticked, and a row of
        // the plan the DJ sees and can untick, never applied silently.
        auto dropped = base;
        dropped.declined.erase(genreItemKey("music/a.mp3"));
        const auto q = planGenres(w, dropped, true, recorded);
        const auto *ticked = tickedOf(q, genreItemKey("music/a.mp3"));
        assert(ticked && ticked->header.checkedByDefault && !ticked->header.conflict
               && ticked->header.reason == EngineUpdateReason::RekordboxChanged && ticked->genre == "House"
               && ticked->header.reasonText == "rekordbox changed the genre" + Since);
        assert(!conflictOf(q, genreItemKey("music/a.mp3")));
        assert(q.engineOwnKept.empty() && "nothing else is planned for it");
        std::cout << "a genre Seabass wrote asks when rekordbox's differs; without the mark it is ticked OK\n";
    }

    // Genre (#368, §2 of the plan): compared folded, written onto Engine
    // alone, the record's genre the companion's for the exact path.
    {
        using GenreKey = std::pair<std::string, std::string>;
        const auto genreConflict = [](const EngineUpdateProposal &p, const std::string &key) {
            const auto it = std::find_if(p.conflicts.begin(), p.conflicts.end(),
                                         [&](const EngineUpdateConflict &c) { return c.header.key == key; });
            return it == p.conflicts.end() ? nullptr : &*it;
        };
        const auto genreRows = [](const std::vector<MetadataEdit> &rows) {
            return std::count_if(rows.begin(), rows.end(),
                                 [](const MetadataEdit &m) { return m.field == MetadataEdit::Field::Genre; });
        };
        World w;
        const std::vector<std::string> names = {"A", "B", "C", "D", "E", "F", "G"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            w.rekordbox.push_back(rb(std::to_string(i + 1), "Music/" + names[i] + ".mp3"));
            w.engine.push_back(en("e" + std::to_string(i + 1), "Music/" + names[i] + ".mp3"));
        }
        const auto base = baselineOf(w);
        const auto at = [](const std::string &name) {
            return GenreKey{"music/" + seabass::application::foldedGenre(name) + ".mp3", "Music/" + name + ".mp3"};
        };
        std::map<GenreKey, std::string> recorded = {{at("A"), "House"}, {at("B"), "House"}, {at("C"), "House"},
                                                    {at("D"), "House"}, {at("E"), "House"}, {at("F"), "House"},
                                                    {at("G"), "house"}};
        // A: rekordbox changed it (b == e, r != b): ticked, rekordbox's spelling.
        w.rekordbox[0].genre = "Techno";
        w.engine[0].genre = "House";
        // B: rekordbox has none where both had one: asks.
        w.engine[1].genre = "House";
        // C: Engine changed it (b == r, e != b): Engine's own, kept.
        w.rekordbox[2].genre = "House";
        w.engine[2].genre = "Disco";
        // D: both changed: asks.
        w.rekordbox[3].genre = "Techno";
        w.engine[3].genre = "Disco";
        // E: case and outer blanks only: the same genre, nothing.
        w.rekordbox[4].genre = " HOUSE ";
        w.engine[4].genre = "house";
        // F: in step with the record: nothing.
        w.rekordbox[5].genre = "House";
        w.engine[5].genre = "House";
        // G: Engine without the genre both had (a new Engine library beside
        // the old record, or the player cleared it): the one question.
        w.rekordbox[6].genre = "House";
        const auto p = planGenres(w, base, true, recorded);
        assert(genreRows(p.metadataToEngine) == 1);
        const auto *a = &p.metadataToEngine[0];
        for (const auto &m : p.metadataToEngine) {
            if (m.field == MetadataEdit::Field::Genre) {
                a = &m;
            }
        }
        assert(a->header.key == genreItemKey("music/a.mp3") && a->header.checkedByDefault
               && a->header.reason == EngineUpdateReason::RekordboxChanged && a->genre == "Techno"
               && a->direction == MetadataEdit::Direction::ToEngine);
        assert(a->header.reasonText == "rekordbox changed the genre" + Since);
        const auto *b = genreConflict(p, genreItemKey("music/b.mp3"));
        assert(b && b->header.reason == EngineUpdateReason::OriginUnknown && !b->header.checkedByDefault);
        assert(b->rekordboxSide == "Clear the genre in Engine DJ (rekordbox has none)");
        assert(b->engineSide == "Keep Engine DJ's genre \"House\"");
        assert(std::get<MetadataEdit>(b->rekordboxChoice[0]).genre.empty() && b->engineChoice.empty());
        assert(p.engineOwnKept.size() == 1 && p.engineOwnKept[0].header.key == genreItemKey("music/c.mp3")
               && p.engineOwnKept[0].header.reason == EngineUpdateReason::EngineOwn);
        // Not "on the player": a Restore Metadata writes a gap in Engine's
        // genre too, and the record carries the genre before it (#368 S5).
        assert(p.engineOwnKept[0].header.reasonText
               == "The genre changed in the Engine DJ library after Seabass last recorded the stick");
        const auto *d = genreConflict(p, genreItemKey("music/d.mp3"));
        assert(d && d->header.reason == EngineUpdateReason::BothChanged);
        assert(!genreConflict(p, genreItemKey("music/e.mp3")) && !genreConflict(p, genreItemKey("music/f.mp3")));
        const auto *g = genreConflict(p, UnrecordedGenresItemKey);
        assert(g && g->rekordboxChoice.size() == 1 && !g->header.checkedByDefault
               && "Engine without the recorded genre is never Engine's own change");
        assert(std::get<MetadataEdit>(g->rekordboxChoice[0]).pathKey == "music/g.mp3");
        assert(p.restoresToRekordbox.empty() && p.cuesToRekordbox.empty() && "never toward rekordbox");
        for (const auto &c : p.conflicts) {
            assert(c.engineChoice.empty() && "keeping Engine's writes nothing");
        }
        assert(p.conflicts.size() == 3);

        // A recorded genre that matches neither library: asks, nothing ticked.
        auto neither = recorded;
        neither[at("A")] = "Dub";
        const auto n = planGenres(w, base, true, neither);
        assert(genreRows(n.metadataToEngine) == 0);
        const auto *na = genreConflict(n, genreItemKey("music/a.mp3"));
        assert(na && na->header.reason == EngineUpdateReason::BothChanged);
        // C likewise when the recorded genre is neither side's.
        neither[at("C")] = "Dub";
        assert(planGenres(w, base, true, neither).engineOwnKept.empty());

        // authorUnknown (a save since the record was cut off, or an older
        // Seabass's): A and C ask, nothing ticked, nothing kept as Engine's.
        auto unsure = base;
        unsure.authorUnknown = true;
        const auto u = planGenres(w, unsure, true, recorded);
        assert(genreRows(u.metadataToEngine) == 0);
        const auto *ua = genreConflict(u, genreItemKey("music/a.mp3"));
        const auto *uc = genreConflict(u, genreItemKey("music/c.mp3"));
        assert(ua && ua->header.reason == EngineUpdateReason::OriginUnknown && !ua->header.checkedByDefault);
        assert(uc && uc->header.reason == EngineUpdateReason::OriginUnknown);
        assert(std::none_of(u.engineOwnKept.begin(), u.engineOwnKept.end(),
                            [](const EngineOwnItem &k) { return k.header.key == "genre:music/c.mp3"; }));

        // Nothing recorded (the first Sync): ONE question for every track
        // whose genres differ, unticked; a genre only Engine has is kept.
        const auto f = planGenres(w, base, false, recorded);
        assert(genreRows(f.metadataToEngine) == 0);
        const auto *all = genreConflict(f, UnrecordedGenresItemKey);
        assert(all && f.conflicts.size() == 1 && !all->header.checkedByDefault);
        assert(all->header.reason == EngineUpdateReason::NoBaselineValuesDiffer);
        assert(all->rekordboxChoice.size() == 4 && "A, C, D and G: both set and different, or rekordbox's alone");
        assert(all->rekordboxSide == "Use rekordbox's genre for these 4 tracks in Engine DJ");
        assert(all->engineSide == "Keep Engine DJ's genres" && all->engineChoice.empty());
        assert(all->header.reasonText
               == "4 tracks have a genre in rekordbox that Engine DJ does not have, and Seabass cannot tell which "
                  "side changed it. Choose one side for all, or leave it open.");
        for (const auto &choice : all->rekordboxChoice) {
            const auto &m = std::get<MetadataEdit>(choice);
            assert(m.field == MetadataEdit::Field::Genre && m.direction == MetadataEdit::Direction::ToEngine);
        }
        assert(f.engineOwnKept.size() == 1 && f.engineOwnKept[0].header.key == "genre:music/b.mp3"
               && f.engineOwnKept[0].header.reason == EngineUpdateReason::NoBaselineEngineValue
               && "B: only Engine has one, kept");
        // No record at all, the same.
        const auto none = planGenres(w, std::nullopt, false, {});
        assert(genreConflict(none, UnrecordedGenresItemKey)
               && genreConflict(none, UnrecordedGenresItemKey)->rekordboxChoice.size() == 4);

        // A track recorded under another spelling of its path is not
        // recorded (genreOf is byte for byte): it joins the one question.
        auto spelled = recorded;
        spelled.erase(at("A"));
        spelled[GenreKey{"music/a.mp3", "music/a.mp3"}] = "House";
        const auto sp = planGenres(w, base, true, spelled);
        assert(genreRows(sp.metadataToEngine) == 0);
        assert(genreConflict(sp, UnrecordedGenresItemKey)->rekordboxChoice.size() == 2 && "A and G");

        // A declined question is remembered track by track, each at both
        // its genres: it stays out while they stay as they were, and a
        // changed genre brings back that track alone.
        auto declined = base;
        for (const auto &choice : genreConflict(f, UnrecordedGenresItemKey)->rekordboxChoice) {
            const auto &m = std::get<MetadataEdit>(choice);
            assert(m.header.key == genreItemKey(m.pathKey) && "each answer under its own track's key");
            declined.declined[m.header.key] = m.header.rekordboxState;
        }
        const auto quiet = planGenres(w, declined, false, recorded);
        assert(!genreConflict(quiet, UnrecordedGenresItemKey));
        assert(std::count_if(quiet.declinedSuppressed.begin(), quiet.declinedSuppressed.end(),
                             [](const std::string &k) { return k.rfind("genre:", 0) == 0; })
                   == 4
               && "kept out, and the record keeps the four declines");
        World moved = w;
        moved.rekordbox[3].genre = "Electro";
        const auto movedPlan = planGenres(moved, declined, false, recorded);
        const auto *back = genreConflict(movedPlan, UnrecordedGenresItemKey);
        assert(back && back->rekordboxChoice.size() == 1
               && std::get<MetadataEdit>(back->rekordboxChoice.front()).rekordbox.genre == "Electro"
               && "only the track whose genre changed comes back");
        World engineMoved = w;
        engineMoved.engine[0].genre = "Dub";
        const auto engineMovedPlan = planGenres(engineMoved, declined, false, recorded);
        const auto *engineBack = genreConflict(engineMovedPlan, UnrecordedGenresItemKey);
        assert(engineBack && engineBack->rekordboxChoice.size() == 1 && "Engine's side counts too");
        // An unticked rekordbox change, declined at its genre, stays out.
        auto declinedA = base;
        declinedA.declined[genreItemKey("music/a.mp3")] = a->header.rekordboxState;
        assert(genreRows(planGenres(w, declinedA, true, recorded).metadataToEngine) == 0);

        // A genre a library could not read: never ticked. Engine's is not
        // asked about either: Sync never writes over a genre it could not
        // read, so it is kept and said; rekordbox's gives nothing to write.
        World unread = w;
        unread.engine[0].genre.clear();
        unread.engine[0].genreUnread = true;
        unread.rekordbox[3].genre.clear();
        unread.rekordbox[3].genreUnread = true;
        const auto ur = planGenres(unread, base, true, recorded);
        assert(genreRows(ur.metadataToEngine) == 0);
        assert(!genreConflict(ur, genreItemKey("music/a.mp3")) && "Engine's unread: nothing to ask");
        const auto keptA = std::find_if(ur.engineOwnKept.begin(), ur.engineOwnKept.end(), [](const auto &k) {
            return k.header.key == genreItemKey("music/a.mp3");
        });
        assert(keptA != ur.engineOwnKept.end()
               && keptA->header.reasonText == "Engine DJ's genre of this track could not be read, and is left as it is");
        assert(!genreConflict(ur, genreItemKey("music/d.mp3")) && "rekordbox's unread: nothing planned");
        std::cout << "genres: every branch of the rule, the one question, authorUnknown, unread (#368) OK\n";
    }

    // Comments with a record (#108). A comment Seabass wrote carries its
    // mark in the record (seabassCommentMarker under the comment's key):
    // rekordbox's master.db never saw it, so a rekordbox comment other
    // than it may be rekordbox's change or the export bringing back the
    // old one, and asks. Without the mark rekordbox changed it, and it
    // goes to Engine as always. Engine's own change stays Engine's, both
    // changed asks.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3"), rb("3", "Music/C.mp3"),
                       rb("4", "Music/D.mp3"), rb("5", "Music/E.mp3")};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3"), en("e3", "Music/C.mp3"),
                    en("e4", "Music/D.mp3"), en("e5", "Music/E.mp3")};
        for (auto *side : {&w.rekordbox, &w.engine}) {
            (*side)[0].comment = "edited in Seabass";
            (*side)[2].comment = "same";
            (*side)[3].comment = "same";
            (*side)[4].comment = "rekordbox's own";
        }
        auto base = baselineOf(w);
        base.declined["comment:music/a.mp3"] = seabass::domain::seabassCommentMarker("edited in Seabass");
        // A stale mark: Seabass wrote another comment once, the record moved on.
        base.declined["comment:music/e.mp3"] = seabass::domain::seabassCommentMarker("long gone");
        w.rekordbox[0].comment = "rekordbox's old one";  // the export brought it back
        w.rekordbox[1].comment = "new in rekordbox";      // none recorded, rekordbox has one now
        w.engine[2].comment = "Engine DJ's";                 // Engine changed C
        w.rekordbox[3].comment = "rekordbox's";           // both changed D
        w.engine[3].comment = "Engine DJ's";
        w.rekordbox[4].comment = "rekordbox's newer";     // rekordbox changed E
        const auto p = plan(w, base);
        assert(p.metadataToEngine.size() == 2);
        assert(p.metadataToEngine[0].header.key == "comment:music/b.mp3"
               && p.metadataToEngine[0].header.checkedByDefault
               && p.metadataToEngine[0].header.reason == EngineUpdateReason::RekordboxChanged);
        assert(p.metadataToEngine[1].header.key == "comment:music/e.mp3" && "a stale mark says nothing");
        assert(p.engineOwnKept.size() == 1 && p.engineOwnKept[0].header.key == "comment:music/c.mp3");
        assert(p.conflicts.size() == 2);
        const auto &a = p.conflicts[0];
        assert(a.header.key == "comment:music/a.mp3" && a.header.reason == EngineUpdateReason::OriginUnknown);
        assert(a.header.reasonText
               == "rekordbox's comment is not the one Seabass wrote, which Engine DJ still has: rekordbox may have "
                  "changed it, or an export brought back the old one");
        assert(a.rekordboxSide == "Set the comment in Engine DJ to \"rekordbox's old one\" (rekordbox's)");
        assert(a.engineSide == "Keep Engine DJ's comment \"edited in Seabass\"; rekordbox keeps its own");
        assert(std::get<MetadataEdit>(a.rekordboxChoice[0]).comment == "rekordbox's old one");
        assert(a.engineChoice.empty() && "keeping Engine DJ's writes nothing");
        assert(p.conflicts[1].header.key == "comment:music/d.mp3"
               && p.conflicts[1].header.reason == EngineUpdateReason::BothChanged);
        // Without the mark, A's goes to Engine like any rekordbox change.
        auto unmarked = base;
        unmarked.declined.erase("comment:music/a.mp3");
        const auto q = plan(w, unmarked);
        assert(q.conflicts.size() == 1 && q.metadataToEngine.size() == 3
               && q.metadataToEngine[0].header.key == "comment:music/a.mp3");
        // A comment Seabass cleared that rekordbox has again asks too.
        World cleared;
        cleared.rekordbox = {rb("1", "Music/A.mp3")};
        cleared.engine = {en("e1", "Music/A.mp3")};
        auto clearedBase = baselineOf(cleared);
        clearedBase.declined["comment:music/a.mp3"] = seabass::domain::seabassCommentMarker("");
        cleared.rekordbox[0].comment = "back again";
        const auto c = plan(cleared, clearedBase);
        assert(c.conflicts.size() == 1 && c.metadataToEngine.empty());
        assert(c.conflicts[0].header.reasonText
               == "rekordbox has a comment where Seabass cleared it, and Engine DJ has none: rekordbox may have a "
                  "new one, or an export brought back the old one");
        assert(c.conflicts[0].engineSide == "Leave Engine DJ without a comment; rekordbox keeps its own");
        std::cout << "comments with a record ask where rekordbox's differs (#108) OK\n";
    }

    // A rating kept as Engine's over the one rekordbox's export brought
    // back is remembered (keptRatingAnswer, carried in rememberAs): the
    // next export that brings the same rating back puts Engine's back,
    // ticked, without asking; another rating in rekordbox asks again.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 4)};
        w.engine = {en("e1", "Music/A.mp3", {}, 4)};
        auto base = baselineOf(w);
        base.tracks[0].ratingOrigin = ValueOrigin::Seabass;
        w.rekordbox[0].rating = 2;
        const auto asked = plan(w, base);
        assert(asked.conflicts.size() == 1);
        const auto &back = std::get<MetadataEdit>(asked.conflicts[0].engineChoice[0]);
        assert(back.rememberAs == seabass::domain::keptRatingAnswer(4, "rating:2"));
        assert(std::get<MetadataEdit>(asked.conflicts[0].rekordboxChoice[0]).rememberAs.empty()
               && "taking rekordbox's remembers nothing");

        base.declined["rating:music/a.mp3"] = back.rememberAs;
        const auto again = plan(w, base);
        assert(again.conflicts.empty() && again.metadataToEngine.empty());
        assert(again.restoresToRekordbox.size() == 1);
        const auto &r = again.restoresToRekordbox[0];
        assert(r.header.key == "rating:music/a.mp3" && r.header.checkedByDefault && r.rating == 4);
        assert(r.header.reason == EngineUpdateReason::ExportDropped && r.restoresSeabassWrite);
        assert(r.rememberAs == back.rememberAs && "saved again, it stays remembered");
        assert(r.header.reasonText
               == "rekordbox's export brought back 2 stars again; Engine DJ's 4 stars was kept when Sync last asked, "
                  "so it goes back");
        assert(again.declinedSuppressed.empty() && "the remembered answer is not a decline");

        w.rekordbox[0].rating = 3;  // rekordbox has another rating now
        const auto changed = plan(w, base);
        assert(changed.restoresToRekordbox.empty() && changed.conflicts.size() == 1);
        std::cout << "a rating kept as Engine DJ's is remembered until rekordbox has another OK\n";
    }

    // A declined item stays out while rekordbox's state of it is the one
    // recorded, and resurfaces once rekordbox changes it. A row depending
    // on a declined one stays out with it.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}, 3)};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}, 3)};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        auto base = baselineOf(w);
        w.rekordbox[0].rating = 5;
        w.rekordbox.push_back(rb("2", "Music/B.mp3", {{"P", 1}}));
        const auto first = plan(w, base);
        assert(first.metadataToEngine.size() == 1 && first.tracksToAdd.size() == 1 && first.membership.size() == 1);
        assert(first.metadataToEngine[0].header.rekordboxState == "a2458be5bd5dcd91");  // FNV-1a of "rating:5"
        base.declined["rating:music/a.mp3"] = "a2458be5bd5dcd91";
        base.declined["track:music/b.mp3"] = first.tracksToAdd[0].header.rekordboxState;
        const auto second = plan(w, base);
        assert(second.empty());
        assert((second.declinedSuppressed == Deps{"member:1:music/b.mp3", "rating:music/a.mp3", "track:music/b.mp3"}));
        w.rekordbox[0].rating = 4;
        const auto third = plan(w, base);
        assert(third.metadataToEngine.size() == 1 && third.metadataToEngine[0].rating == 4);
        assert(third.metadataToEngine[0].header.rekordboxState == "a2458ae5bd5dcbde");  // "rating:4"
        assert(third.tracksToAdd.empty() && third.membership.empty());
        std::cout << "declined item suppressed, then resurfacing OK\n";
    }

    // Streaming rows are not tracks on the stick: never planned.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3")};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Streaming/X.flac", {{"P", 0}})};
        w.engine[1].streamingSource = "TIDAL";
        w.importKey = {{"e1", 14204}, {"e2", 14204}};
        const auto p = plan(w, std::nullopt);
        assert(p.empty() && p.engineOwnKept.empty());
        std::cout << "streaming rows ignored OK\n";
    }

    // Two Engine rows for one file: one conflict, nothing else for it.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {}, 5)};
        w.engine = {en("e1", "Music/A.mp3", {}, 3), en("e2", "Music/A.mp3", {}, 3)};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "track:music/a.mp3" && c.header.reason == EngineUpdateReason::DuplicateEngineRows);
        assert(c.header.reasonText == "Engine DJ lists this file 2 times: Clean Up first");
        assert(c.rekordboxChoice.empty() && c.engineChoice.empty());
        assert(c.rekordboxSide.empty() && c.engineSide.empty());
        assert(p.tracksToAdd.empty() && p.metadataToEngine.empty() && p.tracksToRemove.empty());
        std::cout << "two Engine DJ rows for one file OK\n";
    }

    // A file rekordbox lists that is not on the stick: refused, said so,
    // and its membership with it.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/Gone.mp3", {{"P", 1}})};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}})};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        w.missingFiles = {"Music/Gone.mp3"};
        const auto p = plan(w, std::nullopt);
        assert(p.tracksToAdd.empty() && p.membership.empty());
        assert(p.notAdded.size() == 1);
        assert(p.notAdded[0].header.key == "track:music/gone.mp3" && !p.notAdded[0].header.checkedByDefault);
        assert(p.notAdded[0].header.reason == EngineUpdateReason::FileNotOnStick);
        assert(p.notAdded[0].header.reasonText
               == "rekordbox lists this file and the stick does not have it: nothing to add");
        assert(p.empty());
        std::cout << "file not on the stick refused OK\n";
    }

    // No baseline: a member only Engine's copy holds is a conflict; a
    // copy of the same song rekordbox no longer lists makes room for the
    // one rekordbox's playlist holds.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3"), rb("3", "Music/S2.mp3", {{"P", 1}})};
        w.rekordbox[2].title = "Song";
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/S2.mp3"), en("e4", "Music/S1.mp3", {{"P", 2}})};
        w.engine[2].title = "Song";
        w.engine[3].title = "Song";
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        w.importKey = {{"e1", 1}, {"e2", 1}, {"e3", 1}, {"e4", 0}};
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.size() == 1);
        assert(p.conflicts[0].header.key == "member:1:music/b.mp3");
        assert(p.conflicts[0].header.reason == EngineUpdateReason::NoBaselineEngineMember);
        assert(p.conflicts[0].header.reasonText
               == "Engine DJ's \"P\" holds this track and rekordbox's does not; no earlier record says which side "
                  "changed it");
        assert(p.conflicts[0].rekordboxSide == "Take it out of \"P\" in Engine DJ");
        assert(p.conflicts[0].engineSide == "Keep it in \"P\"");
        assert(p.membership.size() == 2);
        assert(p.membership[0].kind == MembershipEdit::Kind::Remove && p.membership[0].pathKey == "music/s1.mp3");
        assert(p.membership[0].header.key == "member:1:music/s2.mp3");
        assert(p.membership[0].header.reason == EngineUpdateReason::SameSongCopy);
        assert(p.membership[1].kind == MembershipEdit::Kind::Add && p.membership[1].pathKey == "music/s2.mp3");
        assert(p.membership[1].afterPathKey == "music/a.mp3");
        World after = w;
        apply(after, p, true);
        assert((engineOrder(after, "P") == Deps{"music/a.mp3", "music/s2.mp3"}));
        assert(plan(after, std::nullopt).empty());
        std::cout << "Engine DJ-only member conflict and same-song copy swap OK\n";
    }

    // #508, the review's M2: a track entry of export.pdb that did not read
    // is not in rekordbox's list, and may be any track rekordbox does not
    // list. Engine's copy of the same song is not swapped out for the one
    // rekordbox adds: it may be that very track.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("3", "Music/S2.mp3", {{"P", 1}})};
        w.rekordbox[1].title = "Song";
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e3", "Music/S2.mp3"), en("e4", "Music/S1.mp3", {{"P", 1}})};
        w.engine[1].title = "Song";
        w.engine[2].title = "Song";
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        w.importKey = {{"e1", 1}, {"e3", 1}, {"e4", 0}};
        const auto whole = plan(w, std::nullopt);
        assert(!whole.membership.empty() && whole.membership[0].header.reason == EngineUpdateReason::SameSongCopy
               && "read whole, the copy is swapped");
        const auto p = plan(w, std::nullopt, 1);
        for (const auto &m : p.membership) {
            if (m.kind == MembershipEdit::Kind::Remove) {
                std::cerr << "offered: take " << m.pathKey << " out of " << m.playlistPath << ": "
                          << m.header.reasonText << "\n";
                assert(false && "no copy is swapped out while a track entry is left out");
            }
        }
        std::cout << "same-song swap held while a track entry is left out OK\n";
    }

    // #508, M2: a small playlist whose only member did not read, renamed
    // in rekordbox and given another track: read whole that is another
    // playlist under the old id (the old one goes, the new one comes
    // without the track). With a track left out it may be the old one
    // renamed, holding the track that did not read: a rename.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3")};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("2", "Music/B.mp3", {{"P2", 0}})};
        w.rekordboxPlaylists = {{"P2", false, 1}};
        const auto whole = plan(w, base);
        assert(whole.playlistsToRename.empty() && !whole.playlistsToDelete.empty()
               && "read whole, another playlist under the id");
        const auto p = plan(w, base, 1);
        eachRow(p, [](const EngineUpdateItemHeader &h) {
            if (parseReusedPlaylistItemKey(h.key)) {
                std::cerr << "offered: " << h.key << ": " << h.reasonText << "\n";
                assert(false && "no other playlist is read into the id while a track entry is left out");
            }
        });
        assert(p.playlistsToDelete.empty());
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].toPath == "P2");
        for (const auto &m : p.membership) {
            if (m.kind == MembershipEdit::Kind::Remove && m.header.checkedByDefault) {
                std::cerr << "ticked: take " << m.pathKey << " out of " << m.playlistPath << ": "
                          << m.header.reasonText << "\n";
                assert(false && "nor is the track that may be the one left out taken out, ticked");
            }
        }
        std::cout << "renamed playlist with a left-out member stays one playlist OK\n";
    }

    // #508, M2: whether a renamed playlist kept enough of its tracks to be
    // the same one counted a member that did not read as lost, and asked
    // on that count. Neither kept nor lost, it is not counted.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"P", 0}}), rb("2", "Music/B.mp3", {{"P", 1}}),
                       rb("3", "Music/C.mp3", {{"P", 2}}), rb("4", "Music/D.mp3")};
        w.engine = {en("e1", "Music/A.mp3", {{"P", 0}}), en("e2", "Music/B.mp3", {{"P", 1}}),
                    en("e3", "Music/C.mp3", {{"P", 2}}), en("e4", "Music/D.mp3")};
        w.rekordboxPlaylists = {{"P", false, 1}};
        w.enginePlaylists = {{"P", false, 1}};
        const auto base = baselineOf(w);
        w.rekordbox = {rb("2", "Music/B.mp3", {{"P2", 0}}), rb("3", "Music/C.mp3"), rb("4", "Music/D.mp3", {{"P2", 1}})};
        w.rekordboxPlaylists = {{"P2", false, 1}};
        const auto asked = [](const EngineUpdateProposal &p) {
            return std::any_of(p.conflicts.begin(), p.conflicts.end(),
                               [](const auto &c) { return c.header.key == "playlist:1"; });
        };
        assert(asked(plan(w, base)) && "read whole, 1 of 3 kept is asked");
        const auto p = plan(w, base, 1);
        for (const auto &c : p.conflicts) {
            if (c.header.key == "playlist:1") {
                std::cerr << "asked: " << c.header.reasonText << "\n";
            }
        }
        assert(!asked(p) && "1 of the 2 rekordbox lists kept: the same playlist renamed");
        assert(p.playlistsToRename.size() == 1 && p.playlistsToRename[0].toPath == "P2");
        std::cout << "a left-out member counts neither kept nor lost OK\n";
    }

    // Idempotence over every section at once: plan, apply, plan again.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Keep", 0}, {"Gone", 0}}, 2), rb("2", "Music/B.mp3", {{"Keep", 1}}),
                       rb("3", "Music/C.mp3", {{"Keep", 2}, {"Old", 0}}), rb("4", "Music/R.mp3", {{"Keep", 3}})};
        w.engine = {en("e1", "Music/A.mp3", {{"Keep", 0}, {"Gone", 0}}, 2), en("e2", "Music/B.mp3", {{"Keep", 1}}),
                    en("e3", "Music/C.mp3", {{"Keep", 2}, {"Old", 0}}), en("e4", "Music/R.mp3", {{"Keep", 3}})};
        w.rekordboxPlaylists = {{"Keep", false, 1}, {"Gone", false, 2}, {"Old", false, 3}};
        w.enginePlaylists = {{"Keep", false, 1}, {"Gone", false, 1}, {"Old", false, 1}};
        const auto base = baselineOf(w);
        // rekordbox: rate A, drop R, add N to Keep and a new folder list,
        // reorder Keep, rename Old, delete Gone.
        w.rekordbox = {rb("1", "Music/A.mp3", {{"Keep", 2}}, 4), rb("2", "Music/B.mp3", {{"Keep", 0}}),
                       rb("3", "Music/C.mp3", {{"Keep", 1}, {"Renamed", 0}}),
                       rb("5", "Music/N.mp3", {{"Keep", 3}, {"Crate/Fresh", 0}})};
        w.rekordboxPlaylists = {{"Keep", false, 1}, {"Renamed", false, 3}, {"Crate", true, 4}, {"Crate/Fresh", false, 5}};
        const auto p = plan(w, base);
        assert(p.conflicts.empty());
        assert(p.tracksToAdd.size() == 1 && p.tracksToRemove.size() == 1);
        assert(p.playlistsToCreate.size() == 2 && p.playlistsToCreate[0].path == "Crate");
        assert((p.playlistsToCreate[1].header.dependsOn == Deps{"playlist:4"}));
        assert(p.playlistsToRename.size() == 1 && p.playlistsToDelete.size() == 1);
        assert(p.playlistsToDelete[0].path == "Gone" && p.playlistsToDelete[0].engineMembers == 1);
        assert(p.metadataToEngine.size() == 1);
        World after = w;
        apply(after, p);
        assert((engineOrder(after, "Keep") == Deps{"music/b.mp3", "music/c.mp3", "music/a.mp3", "music/n.mp3"}));
        assert((engineOrder(after, "Crate/Fresh") == Deps{"music/n.mp3"}));
        const auto again = plan(after, base);
        assert(again.empty());
        // And recorded afresh, as the save will: still nothing.
        assert(plan(after, baselineFrom(after.rekordbox, seabass::testing::titled(after.rekordboxPlaylists), 15132, stickRelative, lowerKey)).empty());
        std::cout << "idempotence OK\n";
    }

    // Step 2 correction: without a baseline only two values that are both
    // set and differ are a conflict. A value only Engine has is Engine's
    // own, kept (removing it would be destructive and unattributed); one
    // only rekordbox has is an addition, checked.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3"), rb("2", "Music/B.mp3"), rb("3", "Music/C.mp3", {}, 5)};
        w.engine = {en("e1", "Music/A.mp3"), en("e2", "Music/B.mp3", {}, 4), en("e3", "Music/C.mp3")};
        w.rekordbox[1].comment = "rekordbox note";
        w.engine[0].comment = "Engine DJ note";
        w.engine[1].comment = "another note";
        const auto p = plan(w, std::nullopt);
        // B: two comments, both set: the one conflict.
        assert(p.conflicts.size() == 1);
        assert(p.conflicts[0].header.key == "comment:music/b.mp3");
        assert(p.conflicts[0].header.reason == EngineUpdateReason::NoBaselineValuesDiffer);
        assert(p.conflicts[0].header.reasonText == "Comments differ and no earlier record says which side changed");
        assert(p.conflicts[0].rekordboxSide == "Set the comment in Engine DJ to \"rekordbox note\" (rekordbox's)");
        assert(p.conflicts[0].engineSide == "Keep Engine DJ's comment \"another note\"");
        // A's comment and B's rating: Engine's own, kept.
        assert(p.engineOwnKept.size() == 2);
        assert(p.engineOwnKept[0].header.key == "comment:music/a.mp3");
        assert(p.engineOwnKept[0].header.reason == EngineUpdateReason::NoBaselineEngineValue);
        assert(p.engineOwnKept[0].header.reasonText
               == "Engine DJ's own comment: rekordbox has none, and with no earlier record nothing is removed");
        assert(p.engineOwnKept[1].header.key == "rating:music/b.mp3");
        assert(p.engineOwnKept[1].header.reason == EngineUpdateReason::NoBaselineEngineValue);
        assert(p.engineOwnKept[1].header.reasonText
               == "Engine DJ's own rating (4 stars): rekordbox has none, and with no earlier record nothing is removed");
        // C's rating: only rekordbox has one, it goes to Engine.
        assert(p.metadataToEngine.size() == 1);
        const auto &m = p.metadataToEngine[0];
        assert(m.header.key == "rating:music/c.mp3" && m.header.checkedByDefault && m.rating == 5);
        assert(m.header.reason == EngineUpdateReason::NoBaselineAddition);
        assert(m.header.reasonText
               == "No earlier record of this stick: rekordbox has a rating (5 stars) and Engine DJ has none");
        World after = w;
        apply(after, p);
        const auto again = plan(after, std::nullopt);
        assert(again.conflicts.size() == 1 && again.metadataToEngine.empty() && again.engineOwnKept.size() == 2);
        std::cout << "no baseline: a value only Engine DJ has is kept, two values a conflict OK\n";
    }

    // Cues, rule A: a cue rekordbox added goes to Engine, one row per
    // track, the SyncPlan written unchanged.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hot(2, 20000));
        const auto p = plan(w, base);
        assert(p.cuesToEngine.size() == 1 && p.cuesToRekordbox.empty() && p.conflicts.empty());
        assert(p.engineOwnKept.empty());
        const auto &c = p.cuesToEngine[0];
        assert(c.header.key == "cue:hot:2:music/a.mp3" && c.pathKey == "music/a.mp3");
        assert(c.header.checkedByDefault && !c.header.conflict);
        assert(c.header.reason == EngineUpdateReason::RekordboxAdded);
        assert(c.header.reasonText == "rekordbox set pad 2 (0:20.000)" + Since);
        assert(c.header.rekordboxState == engineUpdateStateHash("cue:hot:2:cue@20000"));
        assert((itemKeys(c.header) == Deps{"cue:hot:2:music/a.mp3"}));
        assert(c.plan.direction == SyncPlan::Direction::ToB);
        assert(c.plan.match.trackA.sourceId == "1" && c.plan.match.trackB.sourceId == "e1");
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(2, 20000)}));
        assert(c.plan.positionToleranceMs == 250.0);
        assert(p.onlyCues());
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());
        std::cout << "cue added in rekordbox goes to Engine DJ OK\n";
    }

    // Rule A: a pad moved within half a beat is nothing; beyond it, it goes.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues = {hot(1, 10200)};  // 200 ms, under 250
        assert(plan(w, base).empty());
        w.rekordbox[0].cues = {hot(1, 10300)};  // 300 ms
        const auto p = plan(w, base);
        assert(p.cuesToEngine.size() == 1);
        const auto &c = p.cuesToEngine[0];
        assert(c.header.key == "cue:hot:1:music/a.mp3");
        assert(c.header.reason == EngineUpdateReason::RekordboxChanged);
        assert(c.header.reasonText == "rekordbox set pad 1 to 0:10.300 (was 0:10.000)" + Since);
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10300)}));
        std::cout << "cue moved within and beyond tolerance OK\n";
    }

    // Rule C: a pad moved on both sides is a conflict naming both places.
    {
        World w = cuePair({hot(1, 10000), hot(3, 40000)}, {hot(1, 10000), hot(3, 40000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues[0].positionMs = 20000;
        w.engine[0].cues[0].positionMs = 30000;
        const auto p = plan(w, base);
        assert(p.cuesToEngine.empty() && p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "cue:hot:1:music/a.mp3" && c.header.conflict && !c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::BothChanged);
        assert(c.header.reasonText
               == "Pad 1: rekordbox 0:20.000, Engine DJ 0:30.000; both sides changed it since they were last the "
                  "same (recorded 0:10.000)");
        assert(c.rekordboxSide == "Set pad 1 in Engine DJ to 0:20.000, rekordbox's position");
        assert(c.engineSide == "Keep pad 1 in Engine DJ at 0:30.000");
        assert(c.rekordboxChoice.size() == 1 && c.engineChoice.empty());
        const auto &choice = std::get<CueEdit>(c.rekordboxChoice[0]);
        assert(choice.plan.direction == SyncPlan::Direction::ToB);
        assert(sameCueList(choice.plan.cuesToApply, {hot(1, 20000), hot(3, 40000)}));
        assert(p.onlyCues());
        World after = w;
        apply(after, p, true);
        assert(plan(after, base).empty());
        std::cout << "cue moved on both sides is a conflict OK\n";
    }

    // Rule B: cues rekordbox's export dropped. Seabass wrote them: they go
    // back onto rekordbox.
    {
        World w = cuePair({hot(1, 10000), hot(3, 40000), mem(30000)},
                          {hot(1, 10000), hot(3, 40000), hot(2, 30000), mem(30000)});
        auto base = baselineOf(w);
        setOrigin(base, ValueOrigin::Seabass);
        w.rekordbox[0].cues = {hot(3, 40000)};
        const auto p = plan(w, base);
        assert(p.cuesToEngine.empty() && p.conflicts.empty() && p.engineOwnKept.empty());
        assert(p.cuesToRekordbox.size() == 1);
        const auto &c = p.cuesToRekordbox[0];
        assert(c.header.key == "cue:hot:1:music/a.mp3" && c.header.checkedByDefault);
        assert((itemKeys(c.header) == Deps{"cue:hot:1:music/a.mp3", "cue:memory:30000:music/a.mp3"}));
        assert(c.header.reason == EngineUpdateReason::ExportDropped);
        assert(c.header.reasonText == "rekordbox's export dropped 2 cues Seabass had synced from Engine DJ; they go back");
        assert(c.plan.direction == SyncPlan::Direction::ToA);
        assert(sameCueList(c.plan.cuesToApply, {hot(3, 40000), hot(1, 10000), mem(30000)}));
        assert(p.onlyCues());
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());
        std::cout << "Seabass's cues the export dropped go back OK\n";
    }

    // Rule B with Engine holding the cue as its cue point alone: until
    // 2026-10-17 Sync Cue Points copied Engine's cue point onto rekordbox
    // as a memory cue (the baseline says Seabass wrote it), and when
    // rekordbox's re-export dropped it, it went back. The cue point is
    // Engine's own now, not a memory cue, so a memory cue that was only
    // ever its copy stays gone: nothing to write, nothing to ask.
    {
        World w = cuePair({hot(1, 10000), mem(30000)}, {hot(1, 10000), mem(30000)});
        auto base = baselineOf(w);
        setOrigin(base, ValueOrigin::Seabass);
        w.rekordbox[0].cues = {hot(1, 10000)};
        const auto p = plan(w, base);
        assert(p.cuesToEngine.empty() && p.conflicts.empty() && p.engineOwnKept.empty());
        assert(p.cuesToRekordbox.empty() && "Engine DJ's cue point is not a memory cue to put back");
        assert(p.empty());
        std::cout << "a memory cue that was Engine DJ's cue point stays dropped OK\n";
    }

    // Rule B: rekordbox's own cue the DJ deleted there: removed from Engine.
    {
        World w = cuePair({hot(1, 10000), hot(2, 20000)}, {hot(1, 10000), hot(2, 20000)});
        auto base = baselineOf(w);
        setOrigin(base, ValueOrigin::Rekordbox);
        w.rekordbox[0].cues = {hot(1, 10000)};
        const auto p = plan(w, base);
        assert(p.cuesToEngine.size() == 1 && p.cuesToRekordbox.empty() && p.conflicts.empty());
        const auto &c = p.cuesToEngine[0];
        assert(c.header.key == "cue:hot:2:music/a.mp3" && c.header.checkedByDefault);
        assert(c.header.reason == EngineUpdateReason::RekordboxRemoved);
        assert(c.header.reasonText == "rekordbox cleared pad 2 (0:20.000)" + Since);
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000)}));
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());
        std::cout << "rekordbox's own dropped cue removed from Engine DJ OK\n";
    }

    // Rule B: nobody recorded who wrote it. A conflict until 2026-10-10;
    // now an empty rekordbox pad never beats an Engine cue
    // (engineCuesOverEmptyPads): Engine's goes back onto rekordbox,
    // checked.
    {
        World w = cuePair({hot(1, 10000), hot(2, 20000)}, {hot(1, 10000), hot(2, 20000)});
        const auto base = baselineOf(w);  // a read: every origin Unknown
        w.rekordbox[0].cues = {hot(1, 10000)};
        const auto p = plan(w, base);
        assert(p.cuesToEngine.empty() && p.conflicts.empty() && p.cuesToRekordbox.size() == 1);
        const auto &c = p.cuesToRekordbox[0];
        assert(c.header.key == "cue:hot:2:music/a.mp3" && c.header.checkedByDefault && !c.header.conflict);
        assert(c.header.reason == EngineUpdateReason::EngineOverEmptyPad);
        assert(c.header.reasonText == "rekordbox has nothing on pad 2; Engine DJ's cue at 0:20.000 goes back");
        assert(c.plan.direction == SyncPlan::Direction::ToA && c.plan.reason == SyncPlan::Reason::EngineOverEmptyPad);
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(2, 20000)}));
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());
        std::cout << "dropped cue of unknown origin goes back onto rekordbox OK\n";
    }

    // Rule D: Engine changed a pad, rekordbox did not: Engine's own, kept.
    // Engine moving pad 1 is; Engine setting pad 4, which rekordbox holds
    // nothing on, was until 2026-10-10 and now goes back onto rekordbox
    // (an empty rekordbox pad never beats an Engine cue).
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        w.engine[0].cues = {hot(1, 12000)};
        const auto p = plan(w, base);
        assert(p.empty());
        assert(p.engineOwnKept.size() == 1);
        const auto &k = p.engineOwnKept[0];
        assert(k.header.key == "cue:hot:1:music/a.mp3" && k.header.reason == EngineUpdateReason::EngineOwn);
        assert(k.header.reasonText
               == "Engine DJ set pad 1 to 0:12.000 (was 0:10.000) after Seabass last recorded the stick");
        assert(k.engine.sourceId == "e1");

        World set = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        set.engine[0].cues.push_back(hot(4, 50000));
        const auto q = plan(set, base);
        assert(q.engineOwnKept.empty() && q.conflicts.empty() && q.cuesToRekordbox.size() == 1);
        assert(q.cuesToRekordbox[0].header.reason == EngineUpdateReason::EngineOverEmptyPad);
        assert(q.cuesToRekordbox[0].header.reasonText
               == "rekordbox has nothing on pad 4; Engine DJ's cue at 0:50.000 goes back");
        assert(sameCueList(q.cuesToRekordbox[0].plan.cuesToApply, {hot(1, 10000), hot(4, 50000)}));
        std::cout << "Engine DJ's own cue kept, Engine DJ's new pad goes back OK\n";
    }

    // Junk: a cue in the first second is not a cue under "Ignore cues at
    // 0:00"; with the preference off it is one.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hot(2, 500));
        assert(plan(w, base).empty());
        MatchingPolicy::set(2.0, 10.0, false);
        const auto p = plan(w, base);
        MatchingPolicy::reset();
        assert(p.cuesToEngine.size() == 1);
        assert(p.cuesToEngine[0].header.reasonText == "rekordbox set pad 2 (0:00.500)" + Since);
        std::cout << "junk cue at 0:00 ignored under the policy OK\n";
    }

    // A pad at a memory cue rekordbox dropped, within half a beat but on a
    // pad Engine DJ's import would not have given it: the
    // EngineMemoryOrHotCue question. On the import's own pad it is that
    // memory cue and goes; beyond half a beat it is a hot cue of Engine's.
    {
        World w = cuePair({hot(1, 10000), mem(30000)}, {hot(1, 10000), hot(5, 30100)});
        auto base = baselineOf(w);
        setOrigin(base, ValueOrigin::Rekordbox);
        w.rekordbox[0].cues = {hot(1, 10000)};
        const auto p = plan(w, base);
        assert(p.cuesToEngine.empty() && p.conflicts.size() == 1);
        const auto &c = p.conflicts[0];
        assert(c.header.key == "cue:memory:30000:music/a.mp3");
        assert(c.header.reason == EngineUpdateReason::EngineMemoryOrHotCue);
        assert(c.header.reasonText
               == "Engine DJ pad 5 sits where rekordbox had the memory cue at 0:30.000, which it no longer has: that cue "
                  "on Engine DJ, or a hot cue of Engine DJ's own?");
        assert(c.engineChoice.empty());
        assert(c.rekordboxSide == "Remove pad 5 from Engine DJ (rekordbox no longer has the memory cue at 0:30.000)");
        assert(c.engineSide == "Keep pad 5 in Engine DJ as a hot cue of its own");
        const auto &choice = std::get<CueEdit>(c.rekordboxChoice[0]);
        assert(choice.plan.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
        assert(sameCueList(choice.plan.cuesToApply, {hot(1, 10000)}));

        World onImportPad = w;
        onImportPad.engine[0].cues = {hot(1, 10000), hot(2, 30000)};
        const auto q = plan(onImportPad, base);
        assert(q.conflicts.empty() && q.cuesToEngine.size() == 1);
        assert(q.cuesToEngine[0].header.reasonText == "rekordbox removed the memory cue at 0:30.000" + Since);
        assert(sameCueList(q.cuesToEngine[0].plan.cuesToApply, {hot(1, 10000)}));

        World apart = w;
        apart.engine[0].cues = {hot(1, 10000), hot(5, 30400)};
        // A hot cue of Engine's own on a pad rekordbox holds nothing on:
        // it goes back onto rekordbox (engineCuesOverEmptyPads).
        const auto f = plan(apart, base);
        assert(f.conflicts.empty() && f.cuesToEngine.empty() && f.engineOwnKept.empty());
        assert(f.cuesToRekordbox.size() == 1 && f.cuesToRekordbox[0].header.key == "cue:hot:5:music/a.mp3");
        assert(f.cuesToRekordbox[0].header.reason == EngineUpdateReason::EngineOverEmptyPad);
        std::cout << "pad at a memory cue within half a beat asks OK\n";
    }

    // Rule E: no baseline, the cues are what SyncPlanner::plan decides for
    // the pair: a direction is a checked row, a choice a conflict with its
    // reason.
    {
        World w = cuePair({hot(1, 10000), hot(2, 20000)}, {});
        World other = cuePair({hot(1, 10000)}, {hot(1, 20000)}, "Music/B.mp3", "2");
        w.rekordbox.push_back(other.rekordbox[0]);
        w.engine.push_back(other.engine[0]);
        w.importKey["e2"] = 14204;
        const auto p = plan(w, std::nullopt);
        const SyncPlan a = SyncPlanner::plan(SyncMatch{w.rekordbox[0], w.engine[0]}, {}, {});
        const SyncPlan b = SyncPlanner::plan(SyncMatch{w.rekordbox[1], w.engine[1]}, {}, {});
        assert(a.direction == SyncPlan::Direction::ToB && b.needsChoice);
        assert(p.cuesToEngine.size() == 1 && p.conflicts.size() == 1);
        const auto &c = p.cuesToEngine[0];
        assert(c.header.key == "cue:hot:1:music/a.mp3" && c.header.checkedByDefault);
        assert((itemKeys(c.header) == Deps{"cue:hot:1:music/a.mp3", "cue:hot:2:music/a.mp3"}));
        assert(c.header.reason == EngineUpdateReason::NoBaselineCues);
        assert(c.header.reasonText
               == "No earlier record of this stick: rekordbox's cues go to Engine DJ, as Sync Cue Points decides");
        assert(sameCueList(c.plan.cuesToApply, a.cuesToApply));
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(2, 20000)}));
        const auto &k = p.conflicts[0];
        assert(k.header.key == "cue:hot:1:music/b.mp3" && k.header.reason == EngineUpdateReason::NoBaselineCues);
        assert(k.header.reasonText == b.reasonText);
        assert(k.header.reasonText == "Pad 1: rekordbox 0:10.000, Engine DJ 0:20.000");
        assert(k.rekordboxSide == "Use rekordbox's cues in Engine DJ" && k.engineSide == "Copy Engine DJ's cues to rekordbox");
        assert(sameCueList(std::get<CueEdit>(k.rekordboxChoice[0]).plan.cuesToApply, {hot(1, 10000)}));
        const auto &theirs = std::get<CueEdit>(k.engineChoice[0]);
        assert(theirs.plan.direction == SyncPlan::Direction::ToA);
        assert(sameCueList(theirs.plan.cuesToApply, {hot(1, 20000)}));
        World after = w;
        apply(after, p, true);
        assert(plan(after, std::nullopt).empty());
        std::cout << "no baseline: cues as Sync Cue Points decides OK\n";
    }

    // Rule F: an added track's cues ride in its TrackToAdd; a file Engine
    // lists twice gets no cue rows.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        Track n = rb("2", "Music/N.mp3");
        n.cues = {hot(1, 5000)};
        w.rekordbox.push_back(n);
        w.engine[0].cues.clear();
        w.engine.push_back(w.engine[0]);
        w.engine[1].sourceId = "e9";
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 1 && p.tracksToAdd[0].rekordbox.cues.size() == 1);
        assert(p.cuesToEngine.empty() && p.cuesToRekordbox.empty());
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.reason == EngineUpdateReason::DuplicateEngineRows);
        std::cout << "no cue rows for added tracks or duplicate rows OK\n";
    }

    // An added track carries its cues as the policy says: rekordbox's
    // export pad 1 at 7 ms and a negative "no cue" sentinel are junk
    // (isJunkCue) and never ride into the new Engine row; the real cues do.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        Track n = rb("2", "Music/N.mp3");
        n.cues = {hot(1, 7), mem(-0.5), hot(2, 5000), mem(30000)};
        w.rekordbox.push_back(n);
        const auto p = plan(w, base);
        assert(p.tracksToAdd.size() == 1);
        assert(sameCueList(p.tracksToAdd[0].rekordbox.cues, {hot(2, 5000), mem(30000)}));
        std::cout << "an added track carries no junk cues OK\n";
    }

    // A declined cue item stays out, the track's other items still go, and
    // it resurfaces once rekordbox changes it.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hot(2, 20000));
        const auto first = plan(w, base);
        assert(first.cuesToEngine.size() == 1);
        base.declined["cue:hot:2:music/a.mp3"] = first.cuesToEngine[0].header.rekordboxState;
        const auto second = plan(w, base);
        assert(second.empty());
        assert((second.declinedSuppressed == Deps{"cue:hot:2:music/a.mp3"}));
        w.rekordbox[0].cues.push_back(hot(3, 30000));
        const auto third = plan(w, base);
        assert(third.cuesToEngine.size() == 1);
        assert((itemKeys(third.cuesToEngine[0].header) == Deps{"cue:hot:3:music/a.mp3"}));
        assert(sameCueList(third.cuesToEngine[0].plan.cuesToApply, {hot(1, 10000), hot(3, 30000)}));
        assert((third.declinedSuppressed == Deps{"cue:hot:2:music/a.mp3"}));
        w.rekordbox[0].cues[1].positionMs = 25000;
        const auto fourth = plan(w, base);
        assert(fourth.cuesToEngine.size() == 1 && fourth.declinedSuppressed.empty());
        assert((itemKeys(fourth.cuesToEngine[0].header) == Deps{"cue:hot:2:music/a.mp3", "cue:hot:3:music/a.mp3"}));
        assert(fourth.cuesToEngine[0].header.rekordboxState == engineUpdateStateHash("cue:hot:2:cue@25000"));
        std::cout << "declined cue item suppressed, then resurfacing OK\n";
    }

    // Engine's cue in the first second stays when rekordbox's change goes
    // to Engine, and a memory cue gets another pad (as in Sync Cue Points).
    {
        World w = cuePair({hot(1, 173), hot(2, 20000)}, {hot(1, 173), hot(2, 20000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hot(5, 50000));
        w.rekordbox[0].cues.push_back(mem(30000));
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.cuesToRekordbox.empty() && p.cuesToEngine.size() == 1);
        const auto &cues = p.cuesToEngine[0].plan.cuesToApply;
        const auto at = [&](int pad) {
            return std::find_if(cues.begin(), cues.end(), [&](const CuePoint &c) { return c.hotCueNumber == pad; });
        };
        assert(at(1) != cues.end() && at(1)->positionMs == 173 && "Engine DJ's pad 1 stays");
        assert(at(3) != cues.end() && at(3)->positionMs == 30000 && at(5) != cues.end());
        World after = w;
        apply(after, p);
        assert(plan(after, baselineOf(after)).empty());

        // rekordbox set a real cue on that pad. Recorded with the early
        // one: rekordbox changed it. Not recorded: the DJ is asked.
        World moved = cuePair({hot(1, 173), hot(2, 20000)}, {hot(1, 173), hot(2, 20000)});
        const auto early = baselineOf(moved);
        moved.rekordbox[0].cues[0].positionMs = 40000;
        const auto change = plan(moved, early);
        assert(change.conflicts.empty() && change.cuesToEngine.size() == 1);
        assert(change.cuesToEngine[0].header.reasonText == "rekordbox set pad 1 to 0:40.000 (was 0:00.173)" + Since);
        const auto ask = plan(moved, baselineOf(cuePair({hot(2, 20000)}, {})));
        assert(ask.cuesToEngine.empty() && ask.conflicts.size() == 1);
        assert(ask.conflicts[0].header.reason == EngineUpdateReason::BothChanged);

        // A rekordbox memory cue within half a beat of Engine's early pad,
        // where rekordbox has a real cue: the pad is not that memory cue,
        // and not empty.
        const auto padOne = [](const EngineUpdateProposal &proposal) {
            assert(proposal.cuesToEngine.size() == 1);
            for (const CuePoint &cue : proposal.cuesToEngine[0].plan.cuesToApply) {
                if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                    return cue.positionMs;
                }
            }
            return -1.0;
        };
        {
            // Recorded as rekordbox has it: Engine's own, whatever else goes over.
            std::vector<CuePoint> pads;
            for (int pad = 2; pad <= 7; ++pad) {
                pads.push_back(hot(pad, 29000 + pad * 1000));
            }
            std::vector<CuePoint> recorded = pads;
            recorded.push_back(hot(1, 30000));
            recorded.push_back(mem(1100));
            std::vector<CuePoint> engine = pads;
            engine.push_back(hot(1, 900));
            engine.push_back(mem(50000));
            World full = cuePair(recorded, engine);
            const auto record = baselineOf(full);
            full.rekordbox[0].cues.push_back(hot(8, 37000));
            const auto proposal = plan(full, record);
            assert(proposal.conflicts.empty() && padOne(proposal) == 900);
        }
        {
            World added = cuePair({hot(1, 30000), mem(1005)}, {hot(1, 950)});
            const auto record = baselineOf(added);
            added.rekordbox[0].cues.push_back(hot(2, 60000));
            const auto proposal = plan(added, record);
            assert(proposal.conflicts.empty() && padOne(proposal) == 950);
        }
        {
            // Recorded with the early cue: rekordbox's change, not a question.
            World set = cuePair({hot(1, 900), mem(1100)}, {hot(1, 900), mem(1100)});
            const auto record = baselineOf(set);
            set.rekordbox[0].cues[0].positionMs = 30000;
            const auto proposal = plan(set, record);
            assert(proposal.conflicts.empty() && padOne(proposal) == 30000);
        }
        {
            // Pad 1 is asked about; the row for pad 2 leaves it alone.
            World open = cuePair({hot(1, 30000), hot(2, 60000), mem(1100)}, {hot(1, 900)});
            const auto proposal = plan(open, baselineOf(cuePair({hot(1, 70000), mem(1100)}, {})));
            assert(proposal.conflicts.size() == 1 && padOne(proposal) == 900);
            assert(!proposal.conflicts[0].header.reasonText.contains("empty"));
        }
        std::cout << "Engine DJ's cue in the first second stays OK\n";
    }

    // rekordbox's export put a cue at 0:00 on pad 3, where Engine holds
    // its cue at 1:07.751 (2026-10-10). Whoever the baseline says wrote
    // pad 3, it is export noise: one checked write onto rekordbox with
    // Engine's cue over the 0:00 one, no conflict, nothing onto Engine.
    // Before, an unknown origin asked (OriginUnknown), rekordbox's origin
    // took Engine's cue off (RekordboxRemoved), and Seabass's restored it.
    {
        const std::string text =
            "rekordbox's export put a cue at 0:00 on pad 3 over the cue Engine DJ has at 1:07.751; Engine DJ's goes back";
        for (const ValueOrigin origin : {ValueOrigin::Unknown, ValueOrigin::Rekordbox, ValueOrigin::Seabass}) {
            World w = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
            auto base = baselineOf(w);
            setOrigin(base, origin);
            w.rekordbox[0].cues = {hot(1, 10000), hot(3, 0)};
            const auto p = plan(w, base);
            assert(p.conflicts.empty() && p.cuesToEngine.empty() && p.engineOwnKept.empty());
            assert(p.cuesToRekordbox.size() == 1);
            const auto &c = p.cuesToRekordbox[0];
            assert(c.header.key == "cue:hot:3:music/a.mp3" && c.header.checkedByDefault && !c.header.conflict);
            assert((itemKeys(c.header) == Deps{"cue:hot:3:music/a.mp3"}));
            assert(c.header.reason == EngineUpdateReason::StartCueOverEngine);
            assert(c.header.reasonText == text);
            assert(c.plan.direction == SyncPlan::Direction::ToA && !c.plan.needsChoice);
            assert(c.plan.reason == SyncPlan::Reason::StartCueOverEngine);
            assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(3, 67751)}));
            assert(p.onlyCues());
            World after = w;
            apply(after, p);
            assert(plan(after, base).empty());
            assert(plan(after, baselineFrom(after.rekordbox, seabass::testing::titled(after.rekordboxPlaylists), 15132, stickRelative, lowerKey))
                       .empty());
        }

        // Engine set pad 3 on the deck after the record (B equals R, which
        // was Engine's own and kept): with rekordbox's 0:00 cue over it,
        // Engine's goes onto rekordbox.
        World own = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto ownBase = baselineOf(own);
        own.engine[0].cues.push_back(hot(3, 67751));
        own.rekordbox[0].cues.push_back(hot(3, 0));
        const auto q = plan(own, ownBase);
        assert(q.conflicts.empty() && q.engineOwnKept.empty() && q.cuesToRekordbox.size() == 1);
        assert(q.cuesToRekordbox[0].header.reason == EngineUpdateReason::StartCueOverEngine);
        assert(sameCueList(q.cuesToRekordbox[0].plan.cuesToApply, {hot(1, 10000), hot(3, 67751)}));
        World ownAfter = own;
        apply(ownAfter, q);
        assert(plan(ownAfter, ownBase).empty());
        std::cout << "rekordbox's 0:00 pad over Engine DJ's cue: Engine DJ's goes back OK\n";

        // Engine's default colour for the pad is nobody's choice: the cue
        // goes back over the 0:00 one without it.
        World plain = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
        const auto plainBase = baselineOf(plain);
        plain.engine[0].cues[1].color = "#AA55C4";
        plain.rekordbox[0].cues = {hot(1, 10000), hot(3, 0)};
        const auto d = plan(plain, plainBase);
        assert(d.cuesToRekordbox.size() == 1);
        const auto &applied = d.cuesToRekordbox[0].plan.cuesToApply;
        assert(sameCueList(applied, {hot(1, 10000), hot(3, 67751)}));
        for (const CuePoint &c : applied) {
            assert(c.color.empty() && "Engine's default is not carried back");
        }
        std::cout << "Engine DJ's default pad colour is not carried back OK\n";

        // Engine's shade of the palette colour the 0:00 cue still has: the
        // cue goes back in rekordbox's own colour.
        World shaded = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
        const auto shadedBase = baselineOf(shaded);
        shaded.engine[0].cues[1].color = "#14FF14";
        CuePoint atStart = hot(3, 0);
        atStart.color = "#00FF00";
        atStart.paletteCode = 0x15;
        shaded.rekordbox[0].cues = {hot(1, 10000), atStart};
        const auto s = plan(shaded, shadedBase);
        assert(s.cuesToRekordbox.size() == 1);
        const auto &back = s.cuesToRekordbox[0].plan.cuesToApply;
        assert(sameCueList(back, {hot(1, 10000), hot(3, 67751)}));
        assert(back[1].color == "#00FF00" && "Engine's shade is not carried back");
        std::cout << "Engine DJ's shade of the palette colour is not carried back OK\n";
    }

    // Where Engine holds no cue on the pad, the 0:00 cue stays ignored: not
    // copied onto Engine, nothing written.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hot(3, 0));
        const auto p = plan(w, base);
        assert(p.empty() && p.engineOwnKept.empty());
        assert(plan(w, std::nullopt).empty());
        std::cout << "0:00 pad over an empty Engine DJ pad stays ignored OK\n";
    }

    // A memory cue at 0:00 has no pad: junk under the policy, left out as
    // before, so pad 3 is one rekordbox holds nothing on, not one it put a
    // 0:00 cue over: Engine's goes back as an empty pad's
    // (EngineOverEmptyPad), or comes off Engine where the record says
    // rekordbox put it there.
    {
        World w = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
        auto base = baselineOf(w);  // every origin Unknown
        w.rekordbox[0].cues = {hot(1, 10000), mem(0)};
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.cuesToRekordbox.size() == 1);
        assert(p.cuesToRekordbox[0].header.reason == EngineUpdateReason::EngineOverEmptyPad);
        setOrigin(base, ValueOrigin::Rekordbox);
        const auto q = plan(w, base);
        assert(q.cuesToRekordbox.empty() && q.conflicts.empty() && q.cuesToEngine.size() == 1);
        assert(q.cuesToEngine[0].header.reason == EngineUpdateReason::RekordboxRemoved);
        std::cout << "memory cue at 0:00 is not a pad over Engine DJ's OK\n";
    }

    // With "Ignore cues at 0:00" off the cue at 0:00 is a cue: rekordbox
    // moved pad 3 there, and that goes to Engine, as before.
    {
        World w = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues = {hot(1, 10000), hot(3, 0)};
        MatchingPolicy::set(2.0, 10.0, false);
        const auto p = plan(w, base);
        MatchingPolicy::reset();
        assert(p.cuesToRekordbox.empty() && p.conflicts.empty() && p.cuesToEngine.size() == 1);
        assert(p.cuesToEngine[0].header.reason == EngineUpdateReason::RekordboxChanged);
        assert(p.cuesToEngine[0].header.reasonText == "rekordbox set pad 3 to 0:00.000 (was 1:07.751)" + Since);
        assert(sameCueList(p.cuesToEngine[0].plan.cuesToApply, {hot(1, 10000), hot(3, 0)}));
        std::cout << "0:00 pad with the preference off is rekordbox's change OK\n";
    }

    // With a restore: one write onto rekordbox carries both, the restore's
    // reason first. With a conflict beside it: the conflict depends on the
    // write, and its choice onto rekordbox keeps Engine's pad 3.
    {
        World w = cuePair({hot(1, 10000), hot(2, 20000), hot(3, 67751)},
                          {hot(1, 10000), hot(2, 20000), hot(3, 67751)});
        auto base = baselineOf(w);
        setOrigin(base, ValueOrigin::Seabass);
        w.rekordbox[0].cues = {hot(1, 10000), hot(3, 0)};
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.cuesToEngine.empty() && p.cuesToRekordbox.size() == 1);
        const auto &c = p.cuesToRekordbox[0];
        assert((itemKeys(c.header) == Deps{"cue:hot:2:music/a.mp3", "cue:hot:3:music/a.mp3"}));
        assert(c.header.reason == EngineUpdateReason::ExportDropped);
        assert(c.header.reasonText
               == "rekordbox's export dropped 1 cue Seabass had synced from Engine DJ; it goes back; rekordbox's export "
                  "put a cue at 0:00 on pad 3 over the cue Engine DJ has at 1:07.751; Engine DJ's goes back");
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(3, 67751), hot(2, 20000)}));
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());

        // The conflict beside it is a memory cue nobody recorded the
        // origin of (an empty pad of unknown origin is no conflict now:
        // engineCuesOverEmptyPads), Engine's pad 2 its translation.
        const auto unknown = baselineOf(cuePair({hot(1, 10000), mem(20000), hot(3, 67751)}, {}));
        const auto k = plan(w, unknown);
        assert(k.cuesToEngine.empty() && k.cuesToRekordbox.size() == 1 && k.conflicts.size() == 1);
        assert(k.cuesToRekordbox[0].header.reason == EngineUpdateReason::StartCueOverEngine);
        const auto &conflict = k.conflicts[0];
        assert(conflict.header.reason == EngineUpdateReason::OriginUnknown);
        assert(conflict.header.key == "cue:memory:20000:music/a.mp3");
        assert((conflict.header.dependsOn == Deps{"cue:hot:3:music/a.mp3"}));
        assert(sameCueList(std::get<CueEdit>(conflict.engineChoice[0]).plan.cuesToApply,
                           {hot(1, 10000), hot(3, 67751), mem(20000)}));
        assert(sameCueList(std::get<CueEdit>(conflict.rekordboxChoice[0]).plan.cuesToApply,
                           {hot(1, 10000), hot(3, 67751)}));
        World settled = w;
        apply(settled, k, true);
        assert(plan(settled, unknown).empty());
        std::cout << "0:00 pad rides with a restore and beside a conflict OK\n";
    }

    // No baseline: the fallback is SyncPlanner's plan, which knows the
    // rule, said in the same words.
    {
        World w = cuePair({hot(1, 10000), hot(3, 0)}, {hot(1, 10000), hot(3, 67751)});
        const SyncPlan sync = SyncPlanner::plan(SyncMatch{w.rekordbox[0], w.engine[0]}, {}, {});
        assert(!sync.needsChoice && sync.direction == SyncPlan::Direction::ToA);
        const auto p = plan(w, std::nullopt);
        assert(p.conflicts.empty() && p.cuesToEngine.empty() && p.cuesToRekordbox.size() == 1);
        const auto &c = p.cuesToRekordbox[0];
        assert(c.header.checkedByDefault && c.header.reason == EngineUpdateReason::StartCueOverEngine);
        assert(c.header.reasonText == sync.reasonText);
        assert(c.header.reasonText
               == "rekordbox's export put a cue at 0:00 on pad 3 over the cue Engine DJ has at 1:07.751; Engine DJ's goes "
                  "back");
        assert((itemKeys(c.header) == Deps{"cue:hot:1:music/a.mp3", "cue:hot:3:music/a.mp3"}));
        assert(sameCueList(c.plan.cuesToApply, sync.cuesToApply));
        assert(sameCueList(c.plan.cuesToApply, {hot(1, 10000), hot(3, 67751)}));
        // With a baseline the write is the same.
        World recorded = cuePair({hot(1, 10000), hot(3, 67751)}, {hot(1, 10000), hot(3, 67751)});
        const auto base = baselineOf(recorded);
        assert(sameCueList(plan(w, base).cuesToRekordbox[0].plan.cuesToApply, c.plan.cuesToApply));
        World after = w;
        apply(after, p);
        assert(plan(after, std::nullopt).empty());
        std::cout << "no baseline: the 0:00 pad as Sync Cue Points decides OK\n";
    }

    // WS_NEW, 2026-10-10: "if rb has no cue and engine 1, and rb was
    // synched, engine wins!" Recorded empty, rekordbox holding nothing of
    // a kind on a pad where Engine holds one: Engine's goes onto rekordbox,
    // checked, never a conflict. Engine keeps a cue and a loop on one pad
    // (eight of each), rekordbox one thing a pad, so the page's "Pad 1:
    // rekordbox no cue, Engine 0:30.251; both sides changed it ...
    // (recorded empty)" is a pad where rekordbox holds a loop Engine holds
    // too, and Engine a cue beside it: the pad as a whole differed from
    // the record on both sides, so it was BothChanged, though rekordbox's
    // part of it is the same as Engine's.
    {
        struct Case
        {
            std::vector<CuePoint> rekordbox;
            std::vector<CuePoint> engine;
            std::string text;
        };
        const std::vector<Case> cases = {
            {{}, {hot(1, 30251)},
             "rekordbox has nothing on pad 1; Engine DJ's cue at 0:30.251 goes back"},
            {{}, {hotLoop(1, 30251, 32251)},
             "rekordbox has nothing on pad 1; Engine DJ's loop at 0:30.251 goes back"},
            {{hotLoop(1, 30251, 32251)},
             {hot(1, 30251), hotLoop(1, 30251, 32251)},
             "rekordbox has no cue on pad 1; Engine DJ's cue at 0:30.251 goes back"},
            // #516: rekordbox holds one of the two per pad: Engine's loop
            // goes onto pad 3, the first free one (pad 2 is taken).
            {{hot(1, 30251)},
             {hot(1, 30251), hotLoop(1, 30251, 32251)},
             "rekordbox has nothing on pad 3; Engine DJ's loop at 0:30.251 goes back"},
        };
        for (const Case &c : cases) {
            for (const ValueOrigin origin : {ValueOrigin::Unknown, ValueOrigin::Seabass}) {
                World w = cuePair({hot(2, 50000)}, {hot(2, 50000)});
                auto base = baselineOf(w);  // pad 1 recorded empty
                setOrigin(base, origin);
                w.rekordbox[0].cues.insert(w.rekordbox[0].cues.end(), c.rekordbox.begin(), c.rekordbox.end());
                w.engine[0].cues.insert(w.engine[0].cues.end(), c.engine.begin(), c.engine.end());
                const auto p = plan(w, base);
                if (engineHoldsLoopBesideHotCue(w.engine[0])) {
                    // #516 (round 3, M1): with a record, a track whose Engine
                    // pad holds a hot cue and a loop is held out with a row
                    // that names Sync Cue Points; without one, it is that
                    // page's plan, in its words.
                    assert(p.conflicts.empty() && p.cuesToEngine.empty() && p.cuesToRekordbox.empty());
                    assert(p.engineOwnKept.size() == 1);
                    assert(p.engineOwnKept[0].header.reason == EngineUpdateReason::LoopBesideHotCueHeldOut);
                    assert(!p.engineOwnKept[0].header.checkedByDefault);
                    const SyncPlan sync = SyncPlanner::plan(SyncMatch{w.rekordbox[0], w.engine[0]}, {}, {});
                    const auto f = plan(w, std::nullopt);
                    assert(f.conflicts.empty() && f.cuesToEngine.empty() && f.cuesToRekordbox.size() == 1);
                    // Round 3, S3: where the loop goes is in the row too.
                    assert(sync.reasonText == c.text && !sync.padNote.empty());
                    assert(f.cuesToRekordbox[0].header.reasonText == c.text + ". " + sync.padNote);
                    assert(sync.padNote.find("goes onto pad 3") != std::string::npos);
                    assert(sameCueList(f.cuesToRekordbox[0].plan.cuesToApply, sync.cuesToApply));
                    continue;
                }
                assert(p.conflicts.empty() && p.cuesToEngine.empty() && p.engineOwnKept.empty());
                assert(p.cuesToRekordbox.size() == 1);
                const auto &edit = p.cuesToRekordbox[0];
                assert(edit.header.key == "cue:hot:1:music/a.mp3" && edit.header.checkedByDefault);
                assert(!edit.header.conflict && edit.header.reason == EngineUpdateReason::EngineOverEmptyPad);
                assert(edit.header.reasonText == c.text);
                assert(edit.plan.direction == SyncPlan::Direction::ToA && !edit.plan.needsChoice);
                World after = w;
                apply(after, p);
                // #516: rekordbox holds one of the two per pad, so Engine's
                // loop beside its hot cue 1 is on a pad of its own there.
                assert(sameCuesForSyncWithEngine(after.rekordbox[0], after.engine[0]));
                assert(!engineHoldsLoopBesideHotCue(after.rekordbox[0]));
                assert(plan(after, base).empty());
                assert(plan(after, baselineFrom(after.rekordbox, seabass::testing::titled(after.rekordboxPlaylists), 15132, stickRelative,
                                                lowerKey))
                           .empty());
                // The origin ledger records the write as Seabass's, as the
                // save does with every write onto rekordbox: each cue it
                // changed; one it left as it was keeps the record's origin
                // (#560 review round 3, SHOULD 2a).
                auto ledgered = base;
                assert(recordSeabassWrites(ledgered, {{"music/a.mp3", edit.plan.cuesToApply, std::nullopt}}, {}).empty());
                bool wroteOne = false;
                for (const auto &cue : ledgered.findTrack("music/a.mp3")->cues) {
                    const auto &was = base.findTrack("music/a.mp3")->cues;
                    const auto same = std::find_if(was.begin(), was.end(), [&](const BaselineCue &old) {
                        return old.cue.kind == cue.cue.kind && old.cue.hotCueNumber == cue.cue.hotCueNumber
                            && sameCuePlace(old.cue, cue.cue, 1.0) && old.cue.comment == cue.cue.comment
                            && old.cue.color == cue.cue.color;
                    });
                    assert(cue.origin == (same == was.end() ? ValueOrigin::Seabass : same->origin));
                    wroteOne = wroteOne || same == was.end();
                }
                assert(wroteOne && "the write changed a cue, which is Seabass's");
                assert(plan(after, ledgered).empty());
                // Without a record: what Sync Cue Points decides, in the
                // same words.
                const SyncPlan sync = SyncPlanner::plan(SyncMatch{w.rekordbox[0], w.engine[0]}, {}, {});
                assert(!sync.needsChoice && sync.reason == SyncPlan::Reason::EngineOverEmptyPad);
                const auto f = plan(w, std::nullopt);
                assert(f.conflicts.empty() && f.cuesToEngine.empty() && f.cuesToRekordbox.size() == 1);
                assert(f.cuesToRekordbox[0].header.reason == EngineUpdateReason::EngineOverEmptyPad);
                assert(f.cuesToRekordbox[0].header.reasonText == c.text && sync.reasonText == c.text);
                assert(sameCueList(f.cuesToRekordbox[0].plan.cuesToApply, sync.cuesToApply));
                assert(sameCuesForSync(f.cuesToRekordbox[0].plan.cuesToApply, edit.plan.cuesToApply, 250.0));
            }
        }

        // The one exception: the record holds pad 1 as rekordbox's own,
        // and rekordbox no longer has it. The DJ deleted it in rekordbox:
        // it comes off Engine, checked, as before.
        {
            World x = cuePair({hot(1, 30251), hot(2, 50000)}, {hot(1, 30251), hot(2, 50000)});
            auto xBase = baselineOf(x);
            setOrigin(xBase, ValueOrigin::Rekordbox);
            x.rekordbox[0].cues = {hot(2, 50000)};
            const auto q = plan(x, xBase);
            assert(q.conflicts.empty() && q.cuesToRekordbox.empty() && q.cuesToEngine.size() == 1);
            assert(q.cuesToEngine[0].header.key == "cue:hot:1:music/a.mp3" && q.cuesToEngine[0].header.checkedByDefault);
            assert(q.cuesToEngine[0].header.reason == EngineUpdateReason::RekordboxRemoved);
            assert(sameCueList(q.cuesToEngine[0].plan.cuesToApply, {hot(2, 50000)}));
        }

        // A loop on rekordbox and a cue on Engine, one each on the pad:
        // two things on one pad, a conflict as before, in its words.
        World w = cuePair({hot(2, 50000)}, {hot(2, 50000)});
        const auto base = baselineOf(w);
        w.rekordbox[0].cues.push_back(hotLoop(6, 30251, 32251));
        w.engine[0].cues.push_back(hot(6, 30251));
        const auto p = plan(w, base);
        assert(p.cuesToRekordbox.empty() && p.cuesToEngine.empty() && p.conflicts.size() == 1);
        assert(p.conflicts[0].header.reason == EngineUpdateReason::BothChanged);
        assert(p.conflicts[0].header.reasonText
               == "Pad 6 is a loop on rekordbox and a cue on Engine DJ (0:30.251); both sides changed it since they "
                  "were last the same (recorded empty)");
        std::cout << "an empty rekordbox pad never beats an Engine DJ cue OK\n";
    }

    // Idempotence with cues: a pad moved, a memory cue added (a free pad
    // and the cue point on Engine), Seabass's cue restored, rekordbox's
    // own deletion carried over. Plan, apply, plan again is empty.
    {
        World w = cuePair({hot(1, 10000)}, {hot(1, 10000)});
        const std::vector<std::pair<std::string, std::string>> more = {
            {"Music/B.mp3", "2"}, {"Music/C.mp3", "3"}, {"Music/D.mp3", "4"}};
        for (const auto &[relative, id] : more) {
            World one = cuePair({hot(1, 10000), hot(2, 20000)}, {hot(1, 10000), hot(2, 20000)}, relative, id);
            w.rekordbox.push_back(one.rekordbox[0]);
            w.engine.push_back(one.engine[0]);
            w.importKey["e" + id] = 14204;
        }
        auto base = baselineOf(w);
        base.tracks[2].cues[1].origin = ValueOrigin::Seabass;    // C's pad 2
        base.tracks[3].cues[1].origin = ValueOrigin::Rekordbox;  // D's pad 2
        w.rekordbox[0].cues.push_back(mem(60000));                // A: memory cue added
        w.rekordbox[1].cues[0].positionMs = 12000;                // B: pad 1 moved
        w.rekordbox[2].cues.pop_back();                           // C: export dropped Seabass's pad 2
        w.rekordbox[3].cues.pop_back();                           // D: DJ deleted pad 2
        const auto p = plan(w, base);
        assert(p.conflicts.empty() && p.cuesToEngine.size() == 3 && p.cuesToRekordbox.size() == 1);
        assert(p.cuesToEngine[0].header.key == "cue:memory:60000:music/a.mp3");
        assert(p.cuesToEngine[0].header.reasonText == "rekordbox added the memory cue at 1:00.000" + Since);
        assert(sameCueList(p.cuesToEngine[0].plan.cuesToApply, {hot(1, 10000), hot(2, 60000), mem(60000)}));
        World after = w;
        apply(after, p);
        assert(plan(after, base).empty());
        assert(plan(after, baselineFrom(after.rekordbox, seabass::testing::titled(after.rekordboxPlaylists), 15132, stickRelative, lowerKey)).empty());
        std::cout << "idempotence with cues OK\n";
    }

    // #128: the recorded playlist "X" (id 31, A) moved by rekordbox into the
    // recorded folder "F" (id 30), which Engine DJ deleted since the
    // record. Engine refuses a move into a folder it does not have, so a
    // ticked rename would fail the whole save: a conflict instead.
    // rekordbox's side makes F again and moves X in; Engine's leaves X
    // where it is. Either way the next analysis asks nothing more.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"X", 0}})};
        w.engine = {en("e1", "Music/A.mp3", {{"X", 0}})};
        w.rekordboxPlaylists = {{"F", true, 30}, {"X", false, 31}};
        w.enginePlaylists = {{"F", true, 1}, {"X", false, 1}};
        const auto base = baselineOf(w);
        w.enginePlaylists = {{"X", false, 1}};  // Engine DJ deleted F
        w.rekordbox[0].playlists = {{"F/X", 0}};
        w.rekordboxPlaylists = {{"F", true, 30}, {"F/X", false, 31}};
        const auto p = plan(w, base);
        for (const auto &r : p.playlistsToRename) {
            std::cerr << "FAIL: a ticked rename of \"" << r.fromPath << "\" into \"" << r.toPath
                      << "\", a folder Engine DJ does not have\n";
        }
        assert(p.playlistsToRename.empty() && p.playlistsToCreate.empty() && p.membership.empty());
        const EngineUpdateConflict *c = nullptr;
        for (const auto &conflict : p.conflicts) {
            if (conflict.header.key == "playlist:31") {
                c = &conflict;
            }
        }
        assert(c);
        std::cout << "  #128: " << c->header.reasonText << "\n    [" << c->rekordboxSide << "] [" << c->engineSide
                  << "]\n";
        assert(c->rekordboxChoice.size() == 2 && c->engineChoice.empty());
        const auto *make = std::get_if<PlaylistCreate>(&c->rekordboxChoice[0]);
        const auto *move = std::get_if<PlaylistRename>(&c->rekordboxChoice[1]);
        assert(make && make->path == "F" && make->folder);
        assert(move && move->fromPath == "X" && move->toPath == "F/X");
        // Open: the record keeps X where it was.
        const auto open = recordAfterSave(base, w, p);
        assert(recorded(open, 31) && recorded(open, 31)->path == "X");
        for (const bool rekordboxSide : {true, false}) {
            const auto q = answered(p, "playlist:31", rekordboxSide);
            World after = w;
            apply(after, q);
            assert(hasPlaylist(after, "F/X") == rekordboxSide && hasPlaylist(after, "X") == !rekordboxSide);
            if (rekordboxSide) {
                assert(engineOrder(after, "F/X") == Deps{"music/a.mp3"});
            }
            const auto next = plan(after, recordAfterSave(base, w, q));
            for (const auto &n : next.conflicts) {
                std::cerr << "FAIL: then \"" << n.header.reasonText << "\"\n";
            }
            assert(next.conflicts.empty() && next.playlistsToRename.empty() && next.playlistsToCreate.empty()
                   && next.playlistsToDelete.empty() && next.membership.empty());
        }
        std::cout << "a playlist moved into a folder Engine DJ deleted: a conflict, never a rename that fails the save "
                     "(#128) OK\n";
    }

    // #361: Engine's playlist "X" holds tracks (A, B) and the playlist
    // "X/Sub" (C). On the Pioneer side Seabass made it the folder "X"
    // (id 10) with the child "X tracks" (id 11) for A and B, paired in
    // playlist-tracks-children.tsv. Sync folds the child back into X:
    // never a create of "X/X tracks", rekordbox's adds there land on
    // Engine's X, and a child gone from rekordbox asks before Engine's X
    // loses anything.
    {
        const std::vector<PlaylistTracksChild> pairs = {{"rekordbox", 10, 11, 77, "X"}};
        const auto pioneer = [] {
            World w;
            w.rekordbox = {rb("1", "Music/A.mp3", {{"X/X tracks", 0, 11}}),
                           rb("2", "Music/B.mp3", {{"X/X tracks", 1, 11}}),
                           rb("3", "Music/C.mp3", {{"X/Sub", 0, 12}})};
            w.engine = {en("e1", "Music/A.mp3", {{"X", 0}}), en("e2", "Music/B.mp3", {{"X", 1}}),
                        en("e3", "Music/C.mp3", {{"X/Sub", 0}})};
            w.rekordboxPlaylists = {{"X", true, 10, 0, "X"}, {"X/X tracks", false, 11, 10, "X tracks"},
                                    {"X/Sub", false, 12, 10, "Sub"}};
            // A playlist holding tracks and playlists reads as a folder.
            w.enginePlaylists = {{"X", true, 1}, {"X/Sub", false, 1}};
            w.enginePlaylists[0].hasChildren = true;
            return w;
        }();
        const auto folded = [&](World w, std::optional<RekordboxBaseline> base,
                                const std::vector<PlaylistTracksChild> &with) {
            EngineUpdateInput in;
            in.tracksChildrenGone = foldTracksChildren(w.rekordbox, w.rekordboxPlaylists, base ? &*base : nullptr, with,
                                                       &in.tracksChildrenRenamed);
            // Those folded, as buildEngineUpdateInput() hands them on.
            for (const auto &pair : with) {
                const auto nodeAt = [&w](std::int64_t id) {
                    return std::find_if(w.rekordboxPlaylists.begin(), w.rekordboxPlaylists.end(),
                                        [id](const auto &p) { return static_cast<std::int64_t>(p.id) == id; });
                };
                const auto folder = nodeAt(pair.folderId);
                if (folder != w.rekordboxPlaylists.end() && !folder->folder && nodeAt(pair.childId) == w.rekordboxPlaylists.end()
                    && std::find(in.tracksChildrenGone.begin(), in.tracksChildrenGone.end(), pair) == in.tracksChildrenGone.end()) {
                    in.tracksChildren.push_back(pair);
                }
            }
            in.rekordbox = w.rekordbox;
            in.engine = w.engine;
            in.rekordboxPlaylists = w.readerGivesTitles ? seabass::testing::titled(w.rekordboxPlaylists) : w.rekordboxPlaylists;
            in.enginePlaylists = w.enginePlaylists;
            in.baseline = std::move(base);
            in.currentSequence = 15132;
            in.enginePdbImportKey = w.importKey;
            in.stickRelativeOf = stickRelative;
            in.pathKeyOf = lowerKey;
            return EngineUpdatePlanner::plan(in);
        };
        const auto noTracksChild = [](const EngineUpdateProposal &p) {
            for (const auto &c : p.playlistsToCreate) {
                if (c.path.find("tracks") != std::string::npos) {
                    std::cerr << "FAIL: a create of \"" << c.path << "\"\n";
                    return false;
                }
            }
            for (const auto &m : p.membership) {
                if (m.playlistPath.find("tracks") != std::string::npos) {
                    std::cerr << "FAIL: a member of \"" << m.playlistPath << "\"\n";
                    return false;
                }
            }
            return true;
        };
        const auto removes = [](const EngineUpdateProposal &p) {
            int n = 0;
            for (const auto &m : p.membership) {
                n += m.kind == MembershipEdit::Kind::Remove;
            }
            return n;
        };

        // No pairs: today's plan, the child a playlist Engine lacks.
        {
            const auto p = folded(pioneer, std::nullopt, {});
            assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "X/X tracks");
        }
        // Paired, no record: nothing to do, Engine's X already holds A, B.
        {
            const auto p = folded(pioneer, std::nullopt, pairs);
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
            }
            assert(noTracksChild(p) && p.membership.empty() && p.conflicts.empty() && p.playlistsToDelete.empty());
        }
        // #445. Paired, no record, the child renamed in rekordbox ("Mine").
        const std::vector<PlaylistTracksChild> paired = {{"rekordbox", 10, 11, 1, "X"}};
        const auto mine = [&](const std::string &folder = "X") {
            World w = pioneer;
            w.enginePlaylists[0].id = 1;
            w.enginePlaylists[1].id = 2;
            w.engine[0].playlists = {{"X", 0, 1}};
            w.engine[1].playlists = {{"X", 1, 1}};
            w.engine[2].playlists = {{"X/Sub", 0, 2}};
            w.rekordboxPlaylists = {{folder, true, 10, 0, folder}, {folder + "/Mine", false, 11, 10, "Mine"},
                                    {folder + "/Sub", false, 12, 10, "Sub"}};
            w.rekordbox[0].playlists = {{folder + "/Mine", 0, 11}};
            w.rekordbox[1].playlists = {{folder + "/Mine", 1, 11}};
            w.rekordbox[2].playlists = {{folder + "/Sub", 0, 12}};
            return w;
        };
        // Something else to save beside it: D into the playlist inside.
        const auto withD = [](World w, bool inMine) {
            const std::string folder = w.rekordboxPlaylists[0].path;
            w.rekordbox.push_back(rb("4", "Music/D.mp3", {inMine ? PlaylistMembership{folder + "/Mine", 2, 11}
                                                                 : PlaylistMembership{folder + "/Sub", 1, 12}}));
            w.engine.push_back(en("e4", "Music/D.mp3", {}));
            return w;
        };
        const auto asked = [](const EngineUpdateProposal &p, std::uint32_t id) {
            int n = 0;
            for (const auto &c : p.conflicts) {
                if (c.header.key == playlistItemKey(id) && c.header.reasonText.find("in Browse") != std::string::npos) {
                    assert(!c.header.checkedByDefault && c.rekordboxChoice.empty() && c.engineChoice.empty());
                    ++n;
                }
            }
            return n;
        };
        const auto nothingWritten = [](const EngineUpdateProposal &p) {
            for (const auto &m : p.membership) {
                std::cerr << "FAIL: " << m.pathKey << " proposed for \"" << m.playlistPath << "\", "
                          << (m.header.checkedByDefault ? "ticked" : "not ticked") << "\n";
            }
            for (const auto &c : p.playlistsToCreate) {
                std::cerr << "FAIL: a create of \"" << c.path << "\"\n";
            }
            return p.membership.empty() && p.playlistsToCreate.empty() && p.playlistsToRename.empty()
                && p.playlistsToDelete.empty() && p.tracksToAdd.empty() && p.tracksToRemove.empty();
        };
        // All of its tracks in Engine's X: its own, nothing asked.
        {
            const auto p = folded(mine(), std::nullopt, paired);
            assert(nothingWritten(p) && p.conflicts.empty());
        }
        // A track Engine's X does not hold: asked, nothing proposed for it,
        // and the playlist inside it goes on.
        {
            const World w = withD(mine(), true);
            const auto p = folded(w, std::nullopt, paired);
            assert(nothingWritten(p));
            assert(asked(p, 10) == 1 && p.conflicts.size() == 1);
            assert(p.conflicts[0].header.reasonText.find("rename \"Mine\" to \"X tracks\" in Browse") != std::string::npos
                   && p.conflicts[0].header.reasonText.find("Library Health") == std::string::npos);
            std::cout << "  #445: " << p.conflicts[0].header.reasonText << "\n";

            World more = w;
            more.rekordbox[3].playlists.push_back({"X/Sub", 1, 12});
            const auto q = folded(more, std::nullopt, paired);
            assert(asked(q, 10) == 1 && q.conflicts.size() == 1);
            assert(q.membership.size() == 1 && q.membership[0].playlistPath == "X/Sub"
                   && q.membership[0].header.checkedByDefault && q.membership[0].header.dependsOn.empty());

            // That saved, there is a record, but none of X: asked still.
            World after = more;
            after.engine[3].playlists = {{"X/Sub", 1, 2}};
            World shown = more;  // as the page folds it before the record
            foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, paired);
            const auto record = recordAfterSave(RekordboxBaseline{}, shown, q);
            assert(recorded(record, 12) && !recorded(record, 10));
            const auto again = folded(after, record, paired);
            assert(nothingWritten(again) && asked(again, 10) == 1 && again.conflicts.size() == 1);

            // Settled in Browse: the name Seabass gave it, or a
            // playlist of the user's own beside the folder.
            World named = after;
            named.rekordboxPlaylists[1] = {"X/X tracks", false, 11, 10, "X tracks"};
            for (auto &t : named.rekordbox) {
                for (auto &m : t.playlists) {
                    m.name = m.playlistId == 11 ? "X/X tracks" : m.name;
                }
            }
            const auto own = folded(named, record, paired);
            assert(own.conflicts.empty() && own.membership.size() == 1 && own.membership[0].playlistPath == "X"
                   && own.membership[0].pathKey == "music/d.mp3");
            named.engine[3].playlists.push_back({"X", 2, 1});
            const auto done = folded(named, record, paired);
            assert(nothingWritten(done) && done.conflicts.empty());
            World out = after;
            out.rekordboxPlaylists[1] = {"Mine", false, 11, 0, "Mine"};
            for (auto &t : out.rekordbox) {
                for (auto &m : t.playlists) {
                    m.name = m.playlistId == 11 ? "Mine" : m.name;
                }
            }
            const auto apart = folded(out, record, paired);
            assert(apart.conflicts.empty() && removes(apart) == 0 && apart.playlistsToDelete.empty());
            assert(apart.playlistsToCreate.size() == 1 && apart.playlistsToCreate[0].path == "Mine");
        }
        // Empty, or Engine's X gone, or renamed there, or the folder
        // renamed here: asked, and nothing made a second time.
        {
            World empty = mine();
            empty.rekordbox[0].playlists.clear();
            empty.rekordbox[1].playlists.clear();
            const auto p = folded(empty, std::nullopt, paired);
            assert(nothingWritten(p) && asked(p, 10) == 1);

            World gone = mine();
            gone.enginePlaylists.clear();
            for (auto &t : gone.engine) {
                t.playlists.clear();
            }
            const auto g = folded(gone, std::nullopt, paired);
            assert(nothingWritten(g) && asked(g, 10) == 1);

            World there = mine();
            there.enginePlaylists[0].path = "Y";
            there.enginePlaylists[1].path = "Y/Sub";
            for (auto &t : there.engine) {
                t.playlists[0].name = t.playlists[0].playlistId == 1 ? "Y" : "Y/Sub";
            }
            const auto y = folded(there, std::nullopt, paired);
            assert(nothingWritten(y) && asked(y, 10) == 1);
            assert(std::none_of(y.engineOwnKept.begin(), y.engineOwnKept.end(),
                                [](const auto &kept) { return kept.playlistPath == "Y"; }));
            assert(y.conflicts[0].header.reasonText.find("Library Health says") != std::string::npos);

            const auto here = folded(withD(mine("New"), true), std::nullopt, paired);
            assert(nothingWritten(here) && asked(here, 10) == 1);
        }
        // The folder and Engine's playlist renamed alike: the child is not
        // made in Engine as a playlist of its own, the one beside it goes on.
        {
            World w = withD(mine("New"), true);
            w.rekordbox[3].playlists.push_back({"New/Sub", 1, 12});
            w.enginePlaylists[0].path = "New";
            w.enginePlaylists[1].path = "New/Sub";
            for (auto &t : w.engine) {
                if (!t.playlists.empty()) {
                    t.playlists[0].name = t.playlists[0].playlistId == 1 ? "New" : "New/Sub";
                }
            }
            const auto p = folded(w, std::nullopt, paired);
            assert(asked(p, 10) == 1 && p.conflicts.size() == 1 && p.playlistsToCreate.empty());
            assert(p.conflicts[0].header.reasonText.find("rename \"Mine\" to \"New tracks\" in Browse") != std::string::npos);
            assert(p.membership.size() == 1 && p.membership[0].playlistPath == "New/Sub");
            // Not where an earlier sync made it one: that is settled.
            World had = mine("New");
            const auto known = folded(w, baselineOf(had), paired);
            assert(asked(known, 10) == 0);
        }
        // The folder's id was another playlist's in the record: that one
        // stays there as it was while the question is open.
        {
            World old = mine();
            old.rekordboxPlaylists = {{"Old", false, 10, 0, "Old"}};
            old.rekordbox[0].playlists.clear();
            old.rekordbox[1].playlists.clear();
            old.rekordbox[2].playlists = {{"Old", 0, 10}};
            const auto base = baselineOf(old);
            const World w = withD(mine(), true);
            const auto p = folded(w, base, paired);
            assert(asked(p, 10) == 1);
            World shown = w;
            foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, paired);
            const auto record = recordAfterSave(base, shown, p);
            assert(recorded(record, 10) && recorded(record, 10)->path == "Old"
                   && recorded(record, 10)->members == Deps{"music/c.mp3"});
        }
        // With a record of X as the one playlist, {A, B}: "Mine" refilled
        // with D alone may be another playlist (rekordbox gives ids again).
        // Asked, and neither A nor B goes out of Engine's X.
        {
            World before = mine();
            auto base = baselineOf(before);
            foldTracksChildren(before.rekordbox, before.rekordboxPlaylists, nullptr, paired);
            base = baselineOf(before);
            assert(recorded(base, 10) && !recorded(base, 10)->folder && recorded(base, 10)->members.size() == 2);
            World w = withD(mine(), true);
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists.clear();
            const auto p = folded(w, base, paired);
            assert(nothingWritten(p) && asked(p, 10) == 1 && p.conflicts.size() == 1);
            assert(p.conflicts[0].header.reasonText.find("holds none of the 2 tracks") != std::string::npos);
            std::cout << "  #445: " << p.conflicts[0].header.reasonText << "\n";
            // The playlist inside goes on, and that save leaves X recorded
            // as it was: asked again.
            World more = w;
            more.rekordbox[3].playlists.push_back({"X/Sub", 1, 12});
            const auto q = folded(more, base, paired);
            assert(asked(q, 10) == 1 && q.membership.size() == 1 && q.membership[0].playlistPath == "X/Sub"
                   && q.membership[0].header.checkedByDefault);
            World shown = more;
            foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, paired);
            const auto after = recordAfterSave(base, shown, q);
            assert(recorded(after, 10) && recorded(after, 10)->members == recorded(base, 10)->members);
            more.engine[3].playlists = {{"X/Sub", 1, 2}};
            const auto again = folded(more, after, paired);
            assert(nothingWritten(again) && asked(again, 10) == 1);
            // Half of them kept: the same playlist, its changes as they come.
            World half = withD(mine(), true);
            half.rekordbox[1].playlists.clear();
            const auto h = folded(half, base, paired);
            assert(h.conflicts.empty() && removes(h) == 1 && h.membership.size() == 2);
            for (const auto &m : h.membership) {
                assert(m.playlistPath == "X" && m.header.checkedByDefault);
            }
            // Engine's X holds the same already: nothing to ask.
            World same = w;
            same.engine[0].playlists.clear();
            same.engine[1].playlists.clear();
            same.engine[3].playlists = {{"X", 0, 1}};
            const auto s = folded(same, base, paired);
            assert(nothingWritten(s) && s.conflicts.empty());
        }
        // A record by an older Seabass that synced "Mine" as a playlist of
        // its own, in Engine too: a track added goes there, not into X.
        {
            World had = mine();
            had.enginePlaylists.push_back({"X/Mine", false, 1});
            had.enginePlaylists[2].id = 3;
            had.engine[0].playlists = {{"X/Mine", 0, 3}};
            had.engine[1].playlists = {{"X/Mine", 1, 3}};
            const auto base = baselineOf(had);
            const auto p = folded(withD(had, true), base, paired);
            assert(p.conflicts.empty() && removes(p) == 0 && p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
            assert(p.membership.size() == 1 && p.membership[0].playlistPath == "X/Mine"
                   && p.membership[0].pathKey == "music/d.mp3");
            // Moved out, synced, and moved back in: still its own, and X,
            // recorded with A, is asked about, not emptied.
            World out = mine();
            out.rekordboxPlaylists = {{"X", false, 10, 0, "X"}, {"Mine", false, 11, 0, "Mine"}};
            out.rekordbox[0].playlists = {{"X", 0, 10}};
            out.rekordbox[1].playlists = {{"Mine", 0, 11}};
            out.rekordbox[2].playlists.clear();
            World back = mine();
            back.rekordbox[0].playlists.clear();
            back.rekordbox[2].playlists.clear();
            back.rekordboxPlaylists.pop_back();
            back.enginePlaylists = {{"X", false, 1}, {"Mine", false, 1}};
            back.enginePlaylists[0].id = 1;
            back.enginePlaylists[1].id = 2;
            back.engine[0].playlists = {{"X", 0, 1}};
            back.engine[1].playlists = {{"Mine", 0, 2}};
            back.engine[2].playlists.clear();
            const auto q = folded(back, baselineOf(out), paired);
            assert(removes(q) == 0 && q.playlistsToDelete.empty());
            for (const auto &m : q.membership) {
                assert(m.playlistPath != "X");
            }
            assert(q.playlistsToRename.size() == 1 && q.playlistsToRename[0].toPath == "X/Mine");
            // X's own track is asked about, with the reason.
            assert(std::count_if(q.conflicts.begin(), q.conflicts.end(), [](const EngineUpdateConflict &c) {
                return c.header.reason == EngineUpdateReason::TracksChildGone && c.header.key == "member:10:music/a.mp3";
            }) == 1);
        }
        // A re-export's ids at another folder, whose playlist shares nothing
        // with Engine's X: no concern of the pairing's, planned as it is.
        {
            World w = mine("Other");
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists.clear();
            w = withD(w, true);
            const auto p = folded(w, std::nullopt, paired);
            assert(asked(p, 10) == 0);
            assert(std::any_of(p.playlistsToCreate.begin(), p.playlistsToCreate.end(),
                               [](const auto &c) { return c.path == "Other/Mine"; }));
        }
        // Paired, no record, Engine's X emptied of its own tracks (only
        // X/Sub under it): still Engine's playlist with a child, not a
        // folder Seabass marked (#360), so no "rename one of the two"
        // conflict; A and B go back into X.
        {
            World w = pioneer;
            w.engine[0].playlists.clear();
            w.engine[1].playlists.clear();
            const auto p = folded(w, std::nullopt, pairs);
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
            }
            std::set<std::string> addedToX;
            for (const auto &m : p.membership) {
                if (m.kind == MembershipEdit::Kind::Add && m.playlistPath == "X") {
                    addedToX.insert(m.pathKey);
                }
            }
            assert(noTracksChild(p) && p.conflicts.empty() && removes(p) == 0 && p.playlistsToDelete.empty());
            assert((addedToX == std::set<std::string>{"music/a.mp3", "music/b.mp3"}));
        }
        // Paired, recorded before the fold (the child its own playlist in
        // the record), rekordbox added D to the child: D goes into X.
        // The child renamed in rekordbox ("Mine") folds the same.
        for (const std::string childName : {"X tracks", "Mine"}) {
            const auto base = baselineOf(pioneer);
            World w = pioneer;
            w.rekordboxPlaylists[1].path = "X/" + childName;
            w.rekordboxPlaylists[1].name = childName;
            for (auto &t : w.rekordbox) {
                for (auto &m : t.playlists) {
                    if (m.playlistId == 11) {
                        m.name = "X/" + childName;
                    }
                }
            }
            w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"X/" + childName, 2, 11}}));
            const auto p = folded(w, base, pairs);
            assert(noTracksChild(p) && p.playlistsToDelete.empty() && p.playlistsToRename.empty());
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
            }
            assert(p.conflicts.empty() && removes(p) == 0);
            assert(p.tracksToAdd.size() == 1);
            const MembershipEdit *add = nullptr;
            for (const auto &m : p.membership) {
                if (m.kind == MembershipEdit::Kind::Add) {
                    assert(!add);
                    add = &m;
                }
            }
            assert(add && add->playlistPath == "X" && add->pdbId == 10 && add->pathKey == "music/d.mp3"
                   && add->afterPathKey == "music/b.mp3" && add->header.checkedByDefault);
        }
        // The child deleted in rekordbox, or moved out of X: Engine's X
        // keeps A and B unless the DJ says otherwise, one question each.
        for (const bool moved : {false, true}) {
            auto base = baselineOf(pioneer);
            foldTracksChildren(*std::make_unique<std::vector<Track>>(pioneer.rekordbox),
                               *std::make_unique<std::vector<PlaylistInfo>>(pioneer.rekordboxPlaylists), &base, pairs);
            World w = pioneer;
            if (moved) {
                w.rekordboxPlaylists[1] = {"X tracks", false, 11, 0, "X tracks"};
                w.rekordbox[0].playlists = {{"X tracks", 0, 11}};
                w.rekordbox[1].playlists = {{"X tracks", 1, 11}};
            } else {
                w.rekordboxPlaylists.erase(w.rekordboxPlaylists.begin() + 1);
                w.rekordbox[0].playlists.clear();
                w.rekordbox[1].playlists.clear();
            }
            const auto p = folded(w, base, pairs);
            assert(removes(p) == 0 && p.playlistsToDelete.empty());
            int asked = 0;
            for (const auto &c : p.conflicts) {
                if (c.header.reason != EngineUpdateReason::TracksChildGone) {
                    std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
                    continue;
                }
                ++asked;
                assert(!c.header.checkedByDefault && c.engineChoice.empty() && c.rekordboxChoice.size() == 1);
                const auto *remove = std::get_if<MembershipEdit>(&c.rekordboxChoice[0]);
                assert(remove && remove->kind == MembershipEdit::Kind::Remove && remove->playlistPath == "X");
                assert(c.header.reasonText.find("\"X tracks\"") != std::string::npos
                       && c.header.reasonText.find("Keep it there") != std::string::npos);
                if (asked == 1) {
                    std::cout << "  #361: " << c.header.reasonText << "\n    [" << c.rekordboxSide << "] ["
                              << c.engineSide << "]\n";
                }
            }
            assert(asked == 2 && p.conflicts.size() == 2);
            if (moved) {
                assert(p.playlistsToCreate.size() == 1 && p.playlistsToCreate[0].path == "X tracks");
            } else {
                assert(p.playlistsToCreate.empty());
            }
        }
        const auto sameIn = [](const Track &a, const Track &b) {
            if (a.playlists.size() != b.playlists.size()) {
                return false;
            }
            for (std::size_t i = 0; i < a.playlists.size(); ++i) {
                if (a.playlists[i].name != b.playlists[i].name
                    || a.playlists[i].playlistId != b.playlists[i].playlistId) {
                    return false;
                }
            }
            return true;
        };
        // X and its child deleted in rekordbox, and a new folder "Y" with
        // its playlist "Set 1" got their ids (10, 11): the pair is stale.
        // "Set 1" stays a playlist of its own, nothing lands on Engine's
        // X or a "Y" playlist, and nothing is asked as gone. The same
        // with Y empty (no child at 11), and for the record.
        for (const bool withChild : {true, false}) {
            World w = pioneer;
            w.rekordbox = {rb("1", "Music/A.mp3", {}), rb("2", "Music/B.mp3", {}),
                           rb("4", "Music/D.mp3", {{"Y/Set 1", 0, 11}})};
            w.rekordboxPlaylists = {{"Y", true, 10, 0, "Y"}, {"Y/Set 1", false, 11, 10, "Set 1"}};
            if (!withChild) {
                w.rekordbox[2].playlists.clear();
                w.rekordboxPlaylists.pop_back();
            }
            auto base = baselineOf(w);
            const auto recordedBefore = base.playlists.size();
            auto tracks = w.rekordbox;
            auto lists = w.rekordboxPlaylists;
            const auto gone = foldTracksChildren(tracks, lists, &base, pairs);
            if (!gone.empty() || lists.size() != w.rekordboxPlaylists.size() || !lists[0].folder) {
                std::cerr << "FAIL: reused ids folded or counted gone (" << gone.size() << " gone, " << lists.size()
                          << " nodes)\n";
            }
            assert(gone.empty() && lists.size() == w.rekordboxPlaylists.size() && lists[0].folder);
            assert(sameIn(tracks[2], w.rekordbox[2]));
            assert(base.playlists.size() == recordedBefore);
            const auto p = folded(w, base, pairs);
            for (const auto &m : p.membership) {
                assert(m.playlistPath != "Y" && m.playlistPath != "X");
            }
            for (const auto &c : p.conflicts) {
                assert(c.header.reason != EngineUpdateReason::TracksChildGone);
            }
        }
        // rekordbox numbered the playlists anew: 10 and 11 are now the
        // folder "A" and its playlist "B", X is elsewhere. "A/B" is not
        // folded into Engine's "A".
        {
            World w = pioneer;
            w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"A/B", 0, 11}}));
            w.rekordboxPlaylists = {{"A", true, 10, 0, "A"}, {"A/B", false, 11, 10, "B"},
                                    {"X", true, 20, 0, "X"}, {"X/X tracks", false, 21, 20, "X tracks"},
                                    {"X/Sub", false, 12, 20, "Sub"}};
            for (auto &t : w.rekordbox) {
                for (auto &m : t.playlists) {
                    m.playlistId = m.playlistId == 11 && m.name == "X/X tracks" ? 21 : m.playlistId;
                }
            }
            auto tracks = w.rekordbox;
            auto lists = w.rekordboxPlaylists;
            const auto gone = foldTracksChildren(tracks, lists, nullptr, pairs);
            assert(gone.empty() && lists.size() == w.rekordboxPlaylists.size());
            assert(sameIn(tracks[3], w.rekordbox[3]));
            const auto p = folded(w, std::nullopt, pairs);
            for (const auto &m : p.membership) {
                assert(m.playlistPath != "A");
            }
        }
        // #455: X synced before, then renamed in rekordbox, "X tracks" still
        // in it: a plain rename, never a delete of X beside a new playlist.
        // The record as made before the fold, and as made after it.
        const auto renamedX = [&](const std::string &child) {
            World w = mine("New");
            w.rekordboxPlaylists[1] = {"New/" + child, false, 11, 10, child};
            w.rekordbox[0].playlists = {{"New/" + child, 0, 11}};
            w.rekordbox[1].playlists = {{"New/" + child, 1, 11}};
            // While New is still a folder, as the reader has the titles.
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            return w;
        };
        const auto foldedRecord = [&](const World &w) {
            World shown = w;
            foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, paired);
            return baselineOf(shown);
        };
        const auto onlyRenames = [](const EngineUpdateProposal &p) {
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
            }
            for (const auto &c : p.playlistsToCreate) {
                std::cerr << "FAIL: a create of \"" << c.path << "\"\n";
            }
            for (const auto &d : p.playlistsToDelete) {
                std::cerr << "FAIL: a delete of \"" << d.path << "\"\n";
            }
            for (const auto &r : p.playlistsToRename) {
                std::cerr << "  #455: rename \"" << r.fromPath << "\" to \"" << r.toPath << "\""
                          << (r.header.checkedByDefault ? ", ticked\n" : "\n");
            }
            for (const auto &m : p.membership) {
                std::cerr << "FAIL: " << m.pathKey << " in \"" << m.playlistPath << "\"\n";
            }
            return p.conflicts.empty() && p.playlistsToCreate.empty() && p.playlistsToDelete.empty()
                && p.membership.empty() && p.playlistsToRename.size() == 1 && p.playlistsToRename[0].fromPath == "X"
                && p.playlistsToRename[0].toPath == "New" && p.playlistsToRename[0].header.checkedByDefault;
        };
        for (const bool foldedBefore : {false, true}) {
            const auto base = foldedBefore ? foldedRecord(pioneer) : baselineOf(pioneer);
            assert(onlyRenames(folded(renamedX("X tracks"), base, paired)));
            // Its tracks playlist renamed as well: what it holds tells it.
            assert(onlyRenames(folded(renamedX("Mine"), base, paired)));
            // And with the pairing still at the place X was made in.
            const std::vector<PlaylistTracksChild> old = {{"rekordbox", 10, 11, 1, "Old/X"}};
            assert(onlyRenames(folded(renamedX("X tracks"), base, old)));
            assert(onlyRenames(folded(renamedX("Mine"), base, old)));
            // No playlists inside in Engine any more.
            World bare = renamedX("X tracks");
            bare.enginePlaylists = {{"X", false, 1}};
            bare.enginePlaylists[0].id = 1;
            bare.rekordboxPlaylists.pop_back();
            bare.rekordbox[2].playlists.clear();
            bare.engine[2].playlists.clear();
            World before = pioneer;
            before.rekordboxPlaylists.pop_back();
            before.rekordbox[2].playlists.clear();
            assert(onlyRenames(folded(bare, foldedBefore ? foldedRecord(before) : baselineOf(before), paired)));
        }
        // The ids reused by another folder and its playlist, X recorded:
        // other tracks under another name are not X's.
        {
            World w = renamedX("Set 1");
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists.clear();
            w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"New/Set 1", 0, 11}}));
            w.engine.push_back(en("e4", "Music/D.mp3", {}));
            const auto p = folded(w, foldedRecord(pioneer), paired);
            // Library Health does not list this one: it is not named.
            assert(asked(p, 10) == 1);
            for (const auto &c : p.conflicts) {
                std::cout << "  #455 ids reused: " << c.header.reasonText << "\n";
                assert(c.header.reasonText.find("Library Health") == std::string::npos);
            }
            for (const auto &r : p.playlistsToRename) {
                assert(!r.header.checkedByDefault);
            }
            for (const auto &d : p.playlistsToDelete) {
                assert(!d.header.checkedByDefault);
            }
            for (const auto &m : p.membership) {
                assert(m.playlistPath != "X");
            }
        }
        // #456. The folder above X renamed and synced, so the pairing still
        // has the old path; then "X tracks" renamed: still X's own, never a
        // second playlist.
        {
            const std::vector<PlaylistTracksChild> old = {{"rekordbox", 10, 11, 1, "Old/X"}};
            const auto p = folded(mine(), foldedRecord(pioneer), old);
            for (const auto &c : p.playlistsToCreate) {
                std::cerr << "FAIL: a create of \"" << c.path << "\"\n";
            }
            assert(nothingWritten(p) && p.conflicts.empty());
            // And its tracks playlist deleted: asked, X never another one.
            World without = mine();
            without.rekordboxPlaylists.erase(without.rekordboxPlaylists.begin() + 1);
            without.rekordbox[0].playlists.clear();
            without.rekordbox[1].playlists.clear();
            const auto q = folded(without, foldedRecord(pioneer), old);
            assert(nothingWritten(q) && q.conflicts.size() == 2);
            for (const auto &c : q.conflicts) {
                assert(c.header.reason == EngineUpdateReason::TracksChildGone);
            }
        }
        // #456. X recorded empty, its tracks playlist renamed and filled:
        // nothing recorded tells whose it is, so it is asked. Under the name
        // Seabass gave it, it is X's.
        for (const bool named : {false, true}) {
            World before = pioneer;
            before.rekordbox[0].playlists.clear();
            before.rekordbox[1].playlists.clear();
            World w = mine();
            w.engine[0].playlists.clear();
            w.engine[1].playlists.clear();
            if (named) {
                w.rekordboxPlaylists = pioneer.rekordboxPlaylists;
                w.rekordbox = pioneer.rekordbox;
            }
            const auto p = folded(w, foldedRecord(before), paired);
            if (named) {
                assert(p.conflicts.empty() && p.membership.size() == 2 && p.membership[0].header.checkedByDefault);
                continue;
            }
            assert(nothingWritten(p) && asked(p, 10) == 1 && p.conflicts.size() == 1);
            std::cout << "  #456: " << p.conflicts[0].header.reasonText << "\n";
            assert(p.conflicts[0].header.reasonText.find("Seabass last recorded no tracks for it") != std::string::npos);
            // By the name X has, not the one it was paired under.
            const auto old = folded(w, foldedRecord(before), {{"rekordbox", 10, 11, 1, "Old/X"}});
            assert(old.conflicts.size() == 1 && old.conflicts[0].header.reasonText.find("Old/X") == std::string::npos);
            // Still empty, whatever Engine has in it: nothing to ask about.
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists.clear();
            w.engine = pioneer.engine;
            const auto empty = folded(w, foldedRecord(before), paired);
            assert(nothingWritten(empty) && empty.conflicts.empty());
        }
        // Only the folder renamed, now or in an earlier sync: "X tracks" is
        // still the name Seabass gave it.
        for (const bool synced : {false, true}) {
            World w = renamedX("X tracks");
            w.engine[0].playlists.clear();
            w.engine[1].playlists.clear();
            World before = pioneer;
            before.rekordbox[0].playlists.clear();
            before.rekordbox[1].playlists.clear();
            auto base = foldedRecord(before);
            if (synced) {
                for (auto &list : base.playlists) {
                    list.path = "New" + list.path.substr(1);
                }
                for (auto &list : w.enginePlaylists) {
                    list.path = list.path == "X" ? "New" : "New/Sub";
                }
                w.engine[2].playlists[0].name = "New/Sub";
                w.enginePlaylists = seabass::testing::titled(w.enginePlaylists);
            }
            const auto p = folded(w, base, paired);
            for (const auto &c : p.conflicts) {
                std::cerr << "FAIL: conflict \"" << c.header.reasonText << "\"\n";
            }
            assert(p.conflicts.empty() && p.membership.size() == 2 && p.playlistsToCreate.empty());
        }
        // #456. X deleted in Engine: no name given back brings it back.
        {
            World w = mine();
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists.erase(w.enginePlaylists.begin());
            w.engine[0].playlists.clear();
            w.engine[1].playlists.clear();
            w.rekordbox[0].playlists.clear();
            w.rekordbox[1].playlists.clear();
            w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"X/Mine", 0, 11}}));
            w.engine.push_back(en("e4", "Music/D.mp3", {}));
            const auto p = folded(w, foldedRecord(pioneer), paired);
            assert(asked(p, 10) == 1);
            for (const auto &c : p.conflicts) {
                std::cout << "  #456: " << c.header.reasonText << "\n";
                assert(c.header.reasonText.find("rename \"Mine\"") == std::string::npos);
            }
        }
        // Renamed in Engine: not said to be deleted there. And Library
        // Health is named only where it lists the folder.
        for (const bool other : {false, true}) {
            World w = mine();
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists = {{"Z", true, 1}, {"Z/Sub", false, 2}};
            w.enginePlaylists[0].id = 1;
            w.enginePlaylists[1].id = 2;
            w.engine[0].playlists = {{"Z", 0, 1}};
            w.engine[1].playlists = {{"Z", 1, 1}};
            w.engine[2].playlists = {{"Z/Sub", 0, 2}};
            if (other) {
                w.rekordbox[0].playlists.clear();
                w.rekordbox[1].playlists.clear();
                w.rekordbox.push_back(rb("4", "Music/D.mp3", {{"X/Mine", 0, 11}}));
                w.engine.push_back(en("e4", "Music/D.mp3", {}));
            }
            const auto p = folded(w, foldedRecord(pioneer), paired);
            for (const auto &c : p.conflicts) {
                std::cout << "  #456 renamed in Engine: " << c.header.reasonText << "\n";
                assert(c.header.reasonText.find("was deleted in") == std::string::npos);
            }
            assert(!other || asked(p, 10) == 1);
        }
        // #421: rekordbox has X in "F", Engine at the top level, and no
        // record says so. Not created a second time, nor what is in it:
        // refused, pointing at Library Health. A record of it at "X" makes
        // it a plain move. An Engine playlist that has the id, with other
        // tracks at another path, may be it as well: asked, as Library
        // Health does (#510).
        {
            World w = pioneer;
            for (auto &t : w.rekordbox) {
                for (auto &m : t.playlists) {
                    m.name = "F/" + m.name;
                }
            }
            w.rekordboxPlaylists = {{"F", true, 9, 0, "F"}, {"F/X", true, 10, 9, "X"}, {"F/X/X tracks", false, 11, 10, "X tracks"},
                                    {"F/X/Sub", false, 12, 10, "Sub"}};
            // While X is still a folder, as the reader has the titles.
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists[0].id = 77;
            const auto p = folded(w, std::nullopt, pairs);
            for (const auto &c : p.playlistsToCreate) {
                assert(c.path == "F");
            }
            assert(p.playlistsToDelete.empty() && p.playlistsToRename.empty());
            const auto refused = std::find_if(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) {
                return c.header.reasonText.find("rekordbox has this playlist at \"F/X\"") != std::string::npos
                       && c.header.reasonText.find("in Browse") != std::string::npos;
            });
            assert(refused != p.conflicts.end() && refused->rekordboxChoice.empty() && refused->engineChoice.empty());

            auto base = baselineOf(pioneer);
            const auto moved = folded(w, base, pairs);
            assert(moved.playlistsToRename.size() == 1 && moved.playlistsToRename[0].fromPath == "X"
                   && moved.playlistsToRename[0].toPath == "F/X");

            World other = w;
            other.engine = {en("e4", "Music/D.mp3", {{"G/X", 0}})};
            other.enginePlaylists = {{"G", true, 1}, {"G/X", false, 1}};
            other.enginePlaylists[1].id = 77;
            const auto unsure = folded(other, std::nullopt, pairs);
            assert(std::count_if(unsure.conflicts.begin(), unsure.conflicts.end(), [](const auto &c) {
                       return c.header.reasonText.find("rekordbox has this playlist at \"F/X\"") != std::string::npos
                              && c.rekordboxChoice.empty() && c.engineChoice.empty();
                   }) == 1);
            assert(std::none_of(unsure.playlistsToCreate.begin(), unsure.playlistsToCreate.end(), [](const auto &c) { return c.path != "F"; }));
        }
        // #510: moved or renamed in Engine DJ and not to be told from
        // another playlist, or both at once. Asked, nothing ticked, with a
        // record of it or without; and a playlist made inside it since waits
        // for that, with no answer that makes the folder a second time.
        for (const bool recorded : {false, true}) {
            struct Case {
                std::string what, engineNow, why, toDo;
                bool otherTracks;
            };
            for (const Case &c : {Case{"moved, other tracks", "G/X", "fewer than half of the tracks are the same", "move one of the two", true},
                                  Case{"renamed, other tracks", "Y", "it has another name", "rename one of the two", true},
                                  Case{"moved and renamed", "G/Y", "it has another name", "move and rename one of the two", false}}) {
                const std::string tag = "#510 " + c.what + (recorded ? ", recorded" : "") + ": ";
                World w = pioneer;
                w.rekordboxPlaylists.push_back({"X/New", false, 14, 10, "New"});
                w.rekordbox[2].playlists.push_back({"X/New", 0, 14});
                w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
                w.enginePlaylists.clear();
                if (c.engineNow.starts_with("G/")) {
                    w.enginePlaylists.push_back({"G", true, 1});
                }
                w.enginePlaylists.push_back({c.engineNow, false, 1});
                w.enginePlaylists.back().id = 77;
                for (auto &t : w.engine) {
                    t.playlists.clear();
                }
                if (c.otherTracks) {
                    w.engine.push_back(en("e4", "Music/D.mp3", {{c.engineNow, 0, 77}}));
                } else {
                    w.engine[0].playlists = {{c.engineNow, 0, 77}};
                    w.engine[1].playlists = {{c.engineNow, 1, 77}};
                }
                if (recorded) {
                    // rekordbox took this one out since.
                    std::erase_if(w.rekordbox[1].playlists, [](const auto &m) { return m.playlistId == 11; });
                }
                const auto p = folded(w, recorded ? std::optional(foldedRecord(pioneer)) : std::nullopt, pairs);
                if (recorded) {
                    // Nor taken for done: the record has it as it was.
                    World shown = w;
                    foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, pairs);
                    const auto before = foldedRecord(pioneer);
                    const auto after = recordAfterSave(before, shown, p);
                    const auto membersOf = [](const RekordboxBaseline &record) {
                        const auto x = std::find_if(record.playlists.begin(), record.playlists.end(), [](const auto &l) { return l.path == "X"; });
                        assert(x != record.playlists.end());
                        return x->members;
                    };
                    assert(membersOf(before).size() == 2 && membersOf(after) == membersOf(before));
                }
                int questions = 0;
                for (const auto &conflict : p.conflicts) {
                    const std::string &text = conflict.header.reasonText;
                    std::cout << "  " << tag << text << "\n";
                    questions += text.find("rekordbox has this playlist at \"X\"") != std::string::npos && text.find(c.why) != std::string::npos
                            && text.find(c.toDo) != std::string::npos && text.find("\"" + c.engineNow + "\"") != std::string::npos
                        ? 1
                        : 0;
                    // A track in no playlist any more has a row of its own.
                    assert(text.find("this track") != std::string::npos
                           || (conflict.rekordboxChoice.empty() && conflict.engineChoice.empty() && text.find("deleted") == std::string::npos));
                }
                assert(questions == 1 && p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.playlistsToRename.empty());
                assert(p.membership.empty());
                for (const auto &own : p.engineOwnKept) {
                    assert(own.header.reasonText.find("deleted this playlist") == std::string::npos);
                }
            }
        }
        // Moved in rekordbox since it was paired, and moved and renamed in
        // Engine DJ, with no track in common or none at all: still asked, so
        // between the two steps of "move and rename" none is made (#510).
        for (const bool recorded : {false, true}) {
            for (const bool empty : {false, true}) {
                World w = pioneer;
                for (auto &t : w.rekordbox) {
                    for (auto &m : t.playlists) {
                        m.name = "G/" + m.name;
                    }
                    if (empty) {
                        std::erase_if(t.playlists, [](const auto &m) { return m.playlistId == 11; });
                    }
                }
                w.rekordboxPlaylists = {{"G", true, 9, 0, "G"}, {"G/X", true, 10, 9, "X"},
                                        {"G/X/X tracks", false, 11, 10, "X tracks"}, {"G/X/Sub", false, 12, 10, "Sub"}};
                w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
                w.enginePlaylists = {{"G", true, 1}, {"G/Y", false, 1}};
                w.enginePlaylists[1].id = 77;
                for (auto &t : w.engine) {
                    t.playlists.clear();
                }
                w.engine.push_back(en("e4", "Music/D.mp3", {{"G/Y", 0, 77}}));
                const auto p = folded(w, recorded ? std::optional(foldedRecord(pioneer)) : std::nullopt, pairs);
                int questions = 0;
                for (const auto &c : p.conflicts) {
                    std::cout << "  #510 between two steps" << (recorded ? ", recorded" : "") << (empty ? ", empty: " : ": ") << c.header.reasonText << "\n";
                    questions += c.header.reasonText.find("rekordbox has this playlist at \"G/X\"") != std::string::npos ? 1 : 0;
                    assert(c.header.reasonText.find("this track") != std::string::npos || (c.rekordboxChoice.empty() && c.engineChoice.empty()));
                }
                assert(questions == 1 && p.playlistsToCreate.empty() && p.playlistsToDelete.empty() && p.membership.empty());
            }
        }
        // It is another one, so X was made in Engine DJ, empty: with a record
        // of X too its tracks go in, and are not taken for taken out (#510).
        // With one of them there the others were taken out.
        for (const bool one : {false, true}) {
            World w = pioneer;
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists = {{"X", false, 1}, {"Y", false, 1}};
            w.enginePlaylists[0].id = 90;
            w.enginePlaylists[1].id = 77;
            w.enginePlaylists.push_back({"X/Sub", false, 1});
            w.enginePlaylists.back().id = 91;
            w.engine[0].playlists = {{"Y", 0, 77}};
            w.engine[1].playlists = {{"Y", 1, 77}};
            w.engine[2].playlists = {{"X/Sub", 0, 91}};
            if (one) {
                w.engine[0].playlists.push_back({"X", 0, 90});
            }
            const auto p = folded(w, foldedRecord(pioneer), pairs);
            const auto into = std::count_if(p.membership.begin(), p.membership.end(), [](const auto &m) {
                return m.playlistPath == "X" && m.kind == MembershipEdit::Kind::Add && m.header.checkedByDefault;
            });
            for (const auto &c : p.conflicts) {
                std::cout << "  #510 another one made: " << c.header.reasonText << "\n";
            }
            assert(p.conflicts.empty() && into == (one ? 0 : 2) && p.membership.size() == static_cast<std::size_t>(into));
        }
        // Nor is one filled that nobody is asked about: X put aside in Engine
        // DJ, with its tracks, and a new X made there, which is the DJ's own;
        // or, after a new Engine library, the pairing's id is House's, which
        // rekordbox has too. Empty or with other tracks (#510).
        for (const bool aside : {true, false}) {
            for (const bool otherTracks : {false, true}) {
                World before = pioneer;
                if (!aside) {
                    before.rekordboxPlaylists.push_back({"House", false, 20, 0, "House"});
                    before.rekordbox[2].playlists.push_back({"House", 0, 20});
                }
                World w = before;
                w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
                w.enginePlaylists = {{"X", false, 1}, {"X/Sub", false, 1}, {aside ? "Old/X" : "House", false, 1}};
                w.enginePlaylists[0].id = 90;
                w.enginePlaylists[1].id = 91;
                w.enginePlaylists[2].id = 77;
                if (aside) {
                    w.enginePlaylists.push_back({"Old", true, 1});
                    w.enginePlaylists.back().id = 92;
                }
                for (auto &t : w.engine) {
                    t.playlists.clear();
                }
                w.engine[2].playlists = {{"X/Sub", 0, 91}};
                if (aside) {
                    w.engine[0].playlists = {{"Old/X", 0, 77}};
                    w.engine[1].playlists = {{"Old/X", 1, 77}};
                } else {
                    w.engine[2].playlists.push_back({"House", 0, 77});
                }
                if (otherTracks) {
                    w.engine.push_back(en("e4", "Music/D.mp3", {{"X", 0, 90}}));
                }
                const auto p = folded(w, foldedRecord(before), pairs);
                for (const auto &m : p.membership) {
                    std::cout << "  #510 the DJ's own X" << (aside ? ", put aside: " : ", new library: ") << m.playlistPath << "\n";
                    assert(m.playlistPath != "X" || m.kind != MembershipEdit::Kind::Add);
                }
                assert(p.playlistsToCreate.empty() && p.playlistsToDelete.empty());
            }
        }
        // Y, recorded too, deleted in both; Engine DJ calls X "Y" since. Asked
        // about, so not offered for deletion as Y meanwhile (#510).
        for (const bool sameTracks : {true, false}) {
            World before = pioneer;
            before.rekordboxPlaylists.push_back({"Y", false, 20, 0, "Y"});
            before.rekordbox[sameTracks ? 0 : 2].playlists.push_back({"Y", 0, 20});
            if (sameTracks) {
                before.rekordbox[1].playlists.push_back({"Y", 1, 20});
            }
            World w = pioneer;
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists = {{"Y", false, 1}};
            w.enginePlaylists[0].id = 77;
            for (auto &t : w.engine) {
                t.playlists.clear();
            }
            if (sameTracks) {
                w.engine[0].playlists = {{"Y", 0, 77}};
                w.engine[1].playlists = {{"Y", 1, 77}};
            } else {
                w.engine[2].playlists = {{"Y", 0, 77}};
            }
            const auto record = foldedRecord(before);
            const auto p = folded(w, record, pairs);
            int questions = 0;
            int waiting = 0;
            for (const auto &c : p.conflicts) {
                const std::string &text = c.header.reasonText;
                std::cout << "  #510 deleted and renamed: " << text << "\n";
                questions += text.find("rekordbox has this playlist at \"X\"") != std::string::npos ? 1 : 0;
                waiting += text.find("Settle the question about that one first") != std::string::npos ? 1 : 0;
                assert(text.find("this track") != std::string::npos || (c.rekordboxChoice.empty() && c.engineChoice.empty()));
            }
            assert(questions == 1 && waiting == 1 && p.playlistsToDelete.empty() && p.playlistsToCreate.empty());
            // Nor forgotten: it is offered once that is settled.
            World shown = w;
            foldTracksChildren(shown.rekordbox, shown.rekordboxPlaylists, nullptr, pairs);
            assert(recordAfterSave(record, shown, p).findPlaylistByPath("Y") != nullptr);
        }
        // What is inside that Y waits as well: X's own Sub, and one "Sub" of
        // Y's that rekordbox deleted with it (#510).
        {
            World before = pioneer;
            before.rekordboxPlaylists.push_back({"Y", true, 20, 0, "Y"});
            before.rekordboxPlaylists.push_back({"Y/Sub", false, 21, 20, "Sub"});
            before.rekordbox[2].playlists.push_back({"Y/Sub", 0, 21});
            World w = pioneer;
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists = {{"Y", false, 1}, {"Y/Sub", false, 1}};
            w.enginePlaylists[0].id = 77;
            w.enginePlaylists[1].id = 78;
            for (auto &t : w.engine) {
                t.playlists.clear();
            }
            w.engine[0].playlists = {{"Y", 0, 77}};
            w.engine[1].playlists = {{"Y", 1, 77}};
            w.engine[2].playlists = {{"Y/Sub", 0, 78}};
            const auto p = folded(w, foldedRecord(before), pairs);
            int waiting = 0;
            for (const auto &c : p.conflicts) {
                const std::string &text = c.header.reasonText;
                std::cout << "  #510 inside the asked one: " << text << "\n";
                if (text.find("Settle the question about that one first") != std::string::npos) {
                    assert(c.rekordboxChoice.empty() && c.engineChoice.empty());
                    waiting += text.find("which it is inside,") != std::string::npos ? 1 : 0;
                }
            }
            assert(waiting == 1 && p.playlistsToDelete.empty());
        }
        // Renamed where it was with its tracks, and no record: asked with an
        // answer that renames it back, as without a pairing.
        {
            World w = pioneer;
            w.rekordboxPlaylists = seabass::testing::titled(w.rekordboxPlaylists);
            w.enginePlaylists = {{"Y", false, 1}};
            w.enginePlaylists[0].id = 77;
            for (auto &t : w.engine) {
                t.playlists.clear();
            }
            w.engine[0].playlists = {{"Y", 0, 77}};
            w.engine[1].playlists = {{"Y", 1, 77}};
            const auto p = folded(w, std::nullopt, pairs);
            const auto asked = std::find_if(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) { return !c.rekordboxChoice.empty(); });
            assert(asked != p.conflicts.end() && asked->rekordboxSide.find("Rename \"Y\" to \"X\"") != std::string::npos);
        }
        // A folded membership names the folder by its titles too, never
        // still the child's (#324): the titles are what is compared and
        // written from, the joined name only shown.
        {
            World w = pioneer;
            w.rekordboxPlaylists[0].titles = {"X"};
            w.rekordboxPlaylists[1].titles = {"X", "X tracks"};
            w.rekordboxPlaylists[2].titles = {"X", "Sub"};
            for (auto &t : w.rekordbox) {
                for (auto &m : t.playlists) {
                    m.titles = m.playlistId == 11 ? std::vector<std::string>{"X", "X tracks"} : std::vector<std::string>{"X", "Sub"};
                }
            }
            auto tracks = w.rekordbox;
            auto lists = w.rekordboxPlaylists;
            foldTracksChildren(tracks, lists, nullptr, pairs);
            const auto &moved = tracks[0].playlists[0];
            if (moved.name != "X" || moved.titles != std::vector<std::string>{"X"}) {
                std::cerr << "FAIL: folded membership " << moved.name << " keeps " << moved.titles.size() << " titles, last \""
                          << (moved.titles.empty() ? "" : moved.titles.back()) << "\"\n";
            }
            assert(moved.name == "X" && moved.titles == std::vector<std::string>{"X"});
            assert(tracks[2].playlists[0].titles == (std::vector<std::string>{"X", "Sub"}));
        }
        // A track whose row gives no playlist id: only the child's own titles
        // move it, not those of a top-level playlist called "X/X tracks"
        // (#324).
        {
            auto tracks = pioneer.rekordbox;
            auto lists = seabass::testing::titled(pioneer.rekordboxPlaylists);
            tracks[0].playlists = {{"X/X tracks", 0, 0, {"X", "X tracks"}}};
            tracks[1].playlists = {{"X/X tracks", 0, 0, {"X/X tracks"}}};
            foldTracksChildren(tracks, lists, nullptr, pairs);
            assert(tracks[0].playlists[0].name == "X" && tracks[0].playlists[0].playlistId == 10);
            assert(tracks[1].playlists[0].name == "X/X tracks" && tracks[1].playlists[0].playlistId == 0);
        }
        std::cout << "a tracks child folds back into Engine DJ's playlist; one gone is asked, never removed (#361) OK\n";
    }

    // #360 review SHOULD 5: an empty folder Seabass made in Engine (its mark
    // reads folder=true, no children) next to a rekordbox playlist of the same
    // path holding tracks: the planner never silently puts the tracks into
    // the folder and never silently drops the playlist; it asks. With the mark
    // off (an empty playlist in Engine) the tracks go in, as before.
    {
        World w;
        w.rekordbox = {rb("1", "Music/A.mp3", {{"X", 0}}, 3)};
        w.engine = {en("e1", "Music/A.mp3")};  // no playlist holds it
        w.rekordboxPlaylists = {{"X", false, 9}};
        w.importKey = {{"e1", 14204}};
        // A baseline without any "X": rekordbox's playlist "X" is new since
        // the record, so the planner would put its tracks into Engine's "X".
        World wb;
        wb.rekordbox = {rb("1", "Music/A.mp3")};
        wb.engine = {en("e1", "Music/A.mp3")};
        wb.rekordboxPlaylists = {};
        wb.importKey = {{"e1", 14204}};
        const auto base = baselineOf(wb);

        // The marked empty row: folder through the side store, no children.
        w.enginePlaylists = {{"X", true, 1, {}, 42, false}};
        const auto p = plan(w, base);
        assert(p.playlistsToDelete.empty() && p.playlistsToCreate.empty() && p.playlistsToRename.empty());
        assert(p.membership.empty() && "no track is planned into a folder");
        assert(p.conflicts.size() == 1 && p.conflicts[0].header.key == "playlist:9");
        assert(p.conflicts[0].header.reasonText.find("has a folder \"X\" where rekordbox has a playlist") != std::string::npos);
        assert(p.conflicts[0].rekordboxChoice.empty() && p.conflicts[0].engineChoice.empty()
               && "a refusal: no buttons, the reason says what to do");
        assert(p.engineOwnKept.empty() && "the folder is accounted for by the conflict");
        // The record keeps the playlist, so it comes back at the next sync.
        const auto open = recordAfterSave(base, w, p);
        assert(!recorded(open, 9));

        // The same with the mark off (an empty playlist in Engine): the track
        // goes in, as it always did.
        w.enginePlaylists = {{"X", false, 1, {}, 42, false}};
        const auto q = plan(w, base);
        assert(q.conflicts.empty() && q.playlistsToCreate.empty() && q.playlistsToDelete.empty());
        assert(q.membership.size() == 1 && q.membership[0].kind == MembershipEdit::Kind::Add
               && q.membership[0].playlistPath == "X" && q.membership[0].pathKey == "music/a.mp3");

        // And with no Engine node at "X" at all: the plain create.
        w.enginePlaylists = {};
        const auto r = plan(w, base);
        assert(r.playlistsToCreate.size() == 1 && r.playlistsToCreate[0].path == "X" && !r.playlistsToCreate[0].folder);
        assert(r.membership.size() == 1 && r.membership[0].kind == MembershipEdit::Kind::Add);
        std::cout << "an empty Seabass folder next to a same-named rekordbox playlist: a conflict, never a silent "
                     "drop (#360 review) OK\n";
    }

    // #549: Engine's names and colours stay on the cues it keeps, but where
    // the export changed its own since the record.
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                ++failed;
                std::cerr << "FAILED " << what << "\n";
            }
        };
        const auto named = [](CuePoint cue, const std::string &name, const std::string &colour) {
            cue.comment = name;
            cue.color = colour;
            return cue;
        };
        const auto label = [](const std::vector<CuePoint> &cues, double ms) {
            for (const CuePoint &cue : cues) {
                if (cue.positionMs == ms) {
                    return cue.comment + "|" + cue.color;
                }
            }
            return std::string("no cue");
        };
        const std::string red = "#FF0000";
        const std::string green = "#00FF00";
        const std::string blue = "#0000FF";
        const CuePoint was = named(hot(1, 5000.0), "Old", red);
        const CuePoint wasMemory = named(mem(9000.0), "Old", red);
        struct
        {
            const char *what;
            CuePoint exported;
            CuePoint exportedMemory;
            std::string pad;
            std::string memory;
            std::string engine = "Drop|#00FF00";  // pad 1 and the memory cue there; empty: automatic
            seabass::domain::ValueOrigin origin = seabass::domain::ValueOrigin::Rekordbox;
        } const rows[] = {
            {"nothing changed", was, wasMemory, "Drop|" + green, "Drop|" + green},
            // Changed on both sides: the DJ's own in Engine stays.
            {"both changed", named(was, "New", blue), named(wasMemory, "New", blue), "Drop|" + green, "Drop|" + green},
            {"taken away", named(was, "", ""), named(wasMemory, "", "#000000"), "Drop|" + green, "Drop|" + green},
            // In rekordbox alone: Engine still has the record's, or its own
            // automatic ones.
            {"both", named(was, "New", blue), named(wasMemory, "New", blue), "New|" + blue, "New|" + blue, "Old|" + red},
            {"the name", named(was, "New", red), wasMemory, "New|" + red, "Old|" + red, "Old|" + red},
            {"the colour", named(was, "Old", blue), wasMemory, "Old|" + blue, "Old|" + red, "Old|" + red},
            {"a name of its own", named(was, "New", blue), wasMemory, "Drop|" + blue, "Drop|" + red, "Drop|" + red},
            {"a colour of its own", named(was, "New", blue), wasMemory, "New|" + green, "Old|" + green, "Old|" + green},
            {"automatic", named(was, "New", blue), named(wasMemory, "New", blue), "New|" + blue, "New|" + blue, ""},
            // Seabass wrote the record's, and rekordbox never saw them.
            {"Seabass's", named(was, "New", blue), named(wasMemory, "New", blue), "Old|" + red, "Old|" + red, "Old|" + red,
             seabass::domain::ValueOrigin::Seabass},
        };
        // Engine has the memory cue as a hot cue, on pad 2.
        for (const auto &row : rows) {
            const auto bar = row.engine.find('|');
            const std::string name = row.engine.substr(0, bar);
            const std::string colour = row.engine.empty() ? std::string() : row.engine.substr(bar + 1);
            const std::vector<CuePoint> onEngine = {
                named(hot(1, 5000.0), row.engine.empty() ? "Cue 1" : name, row.engine.empty() ? "#F4D338" : colour),
                named(hot(2, 9000.0), row.engine.empty() ? "Cue 2" : name, row.engine.empty() ? "#EF8130" : colour)};
            auto base = baselineOf(cuePair({was, wasMemory}, onEngine));
            for (BaselineTrack &track : base.tracks) {
                for (BaselineCue &cue : track.cues) {
                    cue.origin = row.origin;
                }
            }
            // Pad 4 is new in the export: the track is written.
            const World w = cuePair({row.exported, row.exportedMemory, named(hot(4, 30000.0), "Fresh", blue)}, onEngine);
            const auto p = plan(w, base);
            expect(p.cuesToEngine.size() == 1 && p.conflicts.empty(), std::string("#549, ") + row.what + ": one row");
            if (p.cuesToEngine.size() != 1) {
                continue;
            }
            const auto &cues = p.cuesToEngine[0].plan.cuesToApply;
            expect(label(cues, 5000.0) == row.pad, std::string("#549, ") + row.what + ": pad 1 is " + label(cues, 5000.0));
            expect(label(cues, 9000.0) == row.memory,
                   std::string("#549, ") + row.what + ": the memory cue is " + label(cues, 9000.0));
            expect(label(cues, 30000.0) == "Fresh|" + blue, std::string("#549, ") + row.what + ": the new pad");
            // Saved, the record has the export's names: the next one is
            // compared with them.
            const auto after = recordAfterSave(base, w, p);
            const BaselineTrack *recordedTrack = after.findTrack("music/a.mp3");
            expect(recordedTrack && std::any_of(recordedTrack->cues.begin(), recordedTrack->cues.end(),
                                                [&](const BaselineCue &c) {
                                                    return c.cue.positionMs == 5000.0
                                                        && c.cue.comment == row.exported.comment;
                                                }),
                   std::string("#549, ") + row.what + ": the record has the export's name");
        }
        // With no record nobody knows what the export changed: Engine's
        // stay on what is only filled in, and an answer is an answer.
        const CuePoint renamed = named(was, "New", blue);
        const std::vector<CuePoint> drop = {named(hot(1, 5000.0), "Drop", green)};
        const auto filled = plan(cuePair({renamed, mem(1500.0)}, drop), std::nullopt);
        expect(filled.cuesToEngine.size() == 1
                   && label(filled.cuesToEngine[0].plan.cuesToApply, 5000.0) == "Drop|" + green,
               "#549: no record, Engine's stay (rows " + std::to_string(filled.cuesToEngine.size()) + ")");
        const auto p = plan(cuePair({renamed, named(hot(4, 30000.0), "Fresh", blue)}, drop), std::nullopt);
        const CueEdit *answer = p.conflicts.size() == 1 && p.conflicts[0].rekordboxChoice.size() == 1
            ? std::get_if<CueEdit>(&p.conflicts[0].rekordboxChoice[0]) : nullptr;
        expect(answer && label(answer->plan.cuesToApply, 5000.0) == "New|" + blue
                   && label(answer->plan.cuesToApply, 30000.0) == "Fresh|" + blue,
               "#549: no record, rekordbox picked: "
                   + (answer ? label(answer->plan.cuesToApply, 5000.0) : std::string("no answer")));
        // Where the place goes, so does the name typed in Engine: the row
        // says so, each cue of the pad for itself.
        const auto rowText = [&](const std::vector<CuePoint> &recordedCues, const std::vector<CuePoint> &exported,
                                 const std::vector<CuePoint> &engine,
                                 seabass::domain::ValueOrigin origin = seabass::domain::ValueOrigin::Rekordbox) {
            auto base = baselineOf(cuePair(recordedCues, recordedCues));
            for (BaselineTrack &track : base.tracks) {
                for (BaselineCue &cue : track.cues) {
                    cue.origin = origin;
                }
            }
            const auto p = plan(cuePair(exported, engine), base);
            // A pad Seabass wrote that rekordbox moved is a question (#560):
            // the names it takes are said there.
            return p.cuesToEngine.size() == 1 ? p.cuesToEngine[0].header.reasonText
                : p.cuesToEngine.empty() && p.conflicts.size() == 1 ? p.conflicts[0].header.reasonText
                                                                    : std::string("no row");
        };
        const auto says = [&](const std::string &text, const std::string &part, const std::string &what) {
            expect(text != "no row" && text.find(part) != std::string::npos, "#549, " + what + ": " + text);
        };
        const auto silent = [&](const std::string &text, const std::string &what) {
            expect(text != "no row" && text.find("name in Engine DJ") == std::string::npos, "#549, " + what + ": " + text);
        };
        const CuePoint drop1 = named(hot(1, 5000.0), "Drop", green);
        says(rowText({was}, {hot(1, 7000.0)}, {drop1}), ", without its name in Engine DJ, \"Drop\"", "moved, no name");
        says(rowText({was}, {named(hot(1, 7000.0), "New", red)}, {drop1}),
             ", and its name in Engine DJ, \"Drop\", becomes \"New\"", "moved, another name");
        silent(rowText({was}, {named(hot(1, 7000.0), "Drop", red)}, {drop1}), "moved, the same name");
        silent(rowText({was}, {named(hot(1, 7000.0), "New", red)}, {was}), "moved, rekordbox's own name");
        says(rowText({was}, {named(hot(1, 7000.0), "New", red)}, {was}, seabass::domain::ValueOrigin::Seabass),
             "\"Old\", becomes \"New\"", "moved, a name Seabass wrote");
        const std::string longName = "A name that is a good deal longer than a row has room for";
        const std::string longText = rowText({was}, {hot(1, 7000.0)}, {named(drop1, longName, green)});
        says(longText, "\"A name that is a good deal", "a long name");
        expect(longText.find(longName) == std::string::npos, "#549, a long name is cut: " + longText);
        // rekordbox moved the cue and put a loop with a name beside it: the
        // loop's name is none for the cue.
        says(rowText({was}, {hot(1, 7000.0), named(hotLoop(1, 40000.0, 42000.0), "Round", blue)}, {drop1}),
             ", without its name in Engine DJ, \"Drop\"", "only the loop is named");
        says(rowText({was}, {named(hotLoop(1, 40000.0, 42000.0), "Round", blue), hot(1, 7000.0)}, {drop1}),
             ", without its name in Engine DJ, \"Drop\"", "only the loop is named, and comes first");
        says(rowText({was, hot(2, 60000.0)}, {hot(2, 60000.0)}, {drop1, hot(2, 60000.0)}),
             ", and its name in Engine DJ, \"Drop\", goes too", "a cleared pad");
        // A memory cue is a pad in Engine.
        says(rowText({was, wasMemory}, {was}, {was, named(hot(2, 9000.0), "Break", green)}),
             ", and its name in Engine DJ, \"Break\", goes too", "a removed memory cue");
        silent(rowText({was, wasMemory}, {was}, {was, named(hot(2, 9000.0), "Old", red)}), "a removed memory cue, its own name");
        // Nobody recorded whose name it was: replaced, and said.
        const CuePoint theirs = named(hot(1, 5000.0), "Theirs", red);
        const CuePoint fresh = named(hot(4, 30000.0), "Fresh", blue);
        says(rowText({drop1}, {theirs, fresh}, {drop1}, seabass::domain::ValueOrigin::Unknown),
             "; pad 1's name in Engine DJ, \"Drop\", becomes \"Theirs\"", "unknown origin");
        silent(rowText({drop1}, {theirs, fresh}, {drop1}), "rekordbox's own name renamed there");
        // A conflict's answer writes the whole track: said there too.
        {
            auto base = baselineOf(cuePair({drop1, hot(3, 60000.0)}, {drop1, hot(3, 60000.0)}));
            for (BaselineTrack &track : base.tracks) {
                for (BaselineCue &cue : track.cues) {
                    cue.origin = seabass::domain::ValueOrigin::Unknown;
                }
            }
            const auto p = plan(cuePair({theirs, hot(3, 70000.0)}, {drop1, hot(3, 80000.0)}), base);
            says(p.conflicts.size() == 1 ? p.conflicts[0].header.reasonText : std::string("no row"),
                 "; if you pick rekordbox's, pad 1's name in Engine DJ, \"Drop\", becomes \"Theirs\"", "in a conflict");
        }
        // Seabass wrote Engine's cue with its fraction and rekordbox's file
        // cut it: the record still knows that Seabass did.
        {
            const CuePoint fraction = named(hot(1, 5026.1), "Drop", green);
            CuePoint loop = named(hotLoop(2, 30000.4, 32000.7), "Round", green);
            auto base = baselineOf(cuePair({fraction, loop}, {fraction, loop}));
            for (BaselineTrack &track : base.tracks) {
                for (BaselineCue &cue : track.cues) {
                    cue.origin = seabass::domain::ValueOrigin::Seabass;
                }
            }
            const auto originsAfter = [&](double at, double loopAt, double loopEnd) {
                const World read = cuePair({named(hot(1, at), "Drop", green), named(hotLoop(2, loopAt, loopEnd), "Round", green)},
                                           {fraction, loop});
                const auto next = nextBaseline(&base, read.rekordbox, read.rekordboxPlaylists, 14205, {}, {}, {}, stickRelative,
                                               lowerKey);
                const BaselineTrack *track = next.findTrack("music/a.mp3");
                std::string text;
                for (const BaselineCue &cue : track ? track->cues : std::vector<BaselineCue>{}) {
                    text += cue.origin == seabass::domain::ValueOrigin::Seabass ? "S" : "-";
                }
                return text;
            };
            expect(originsAfter(5026.0, 30000.0, 32000.0) == "SS", "#549, read back whole: " + originsAfter(5026.0, 30000.0, 32000.0));
            expect(originsAfter(5027.0, 30000.0, 32001.0) == "--", "#549, moved: " + originsAfter(5027.0, 30000.0, 32001.0));
        }
        // A loop added on the pad of a cue that stayed: its name stays too.
        const auto added = plan(cuePair({named(was, "", red), hotLoop(1, 30000.0, 32000.0)},
                                        {named(hot(1, 5000.0), "Drop", green)}),
                                baselineOf(cuePair({was}, {was})));
        const std::string addedText = added.cuesToEngine.size() == 1 ? added.cuesToEngine[0].header.reasonText : "no row";
        expect(addedText != "no row" && addedText.find("without its name") == std::string::npos
                   && label(added.cuesToEngine[0].plan.cuesToApply, 5000.0) == "Drop|" + green,
               "#549, a loop added: " + addedText);
        // Changed names alone list nothing.
        const World same = cuePair({named(was, "New", blue)}, {named(hot(1, 5000.0), "Drop", green)});
        expect(plan(same, baselineOf(cuePair({was}, {was}))).cuesToEngine.empty(), "#549: names alone list nothing");
        if (failed != 0) {
            return 1;
        }
        std::cout << "a kept cue's name and colour stay in Engine unless the export changed them (#549) checked\n";
    }
    testSeabassAdditions();
    testSeabassAdditionsReview();
    testSeabassReplacedCues();
    testSeabassReplacedCuesRound3();
    testMovedCuesStayUndecided();
    testUntaggedMovedTrackRemoval();
    testLeftOpenWithoutARecord();

    std::cout << "engine_update_planning_test: all OK\n";
    return 0;
}
