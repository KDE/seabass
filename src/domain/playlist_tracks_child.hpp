// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

// An Engine playlist that holds tracks and child playlists at once (#361)
// has no counterpart in export.pdb or OneLibrary: there a node is a folder
// or a playlist. Seabass gives it one: the folder, and in it a playlist
// "<name> tracks", first among its children, that holds the Engine
// playlist's own tracks. This pairs the two, so the next save puts tracks
// into the same child and Sync after Rekordbox Export folds the child back
// into the ONE Engine playlist instead of making "<name>/<name> tracks".
//
// Keyed by ids, never by names: a child renamed on the Pioneer side keeps
// its pairing, and one deleted there is seen as gone.
struct PlaylistTracksChild
{
    // "rekordbox" (export.pdb) or "onelibrary" (exportLibrary.db).
    std::string format;
    // The folder's and the child's playlist ids in that library.
    std::int64_t folderId = 0;
    std::int64_t childId = 0;
    // The Engine playlist's Playlist.id.
    std::int64_t engineId = 0;
    // Its path when paired, for a person reading the file and for the
    // messages that name it; never matched on alone (a reused id is told
    // by it in foldTracksChildMemberships()).
    std::string enginePath;

    bool operator==(const PlaylistTracksChild &) const = default;
};

using PlaylistTracksChildren = std::vector<PlaylistTracksChild>;

// The pairing of `format`'s folder `folderId`, or none.
inline const PlaylistTracksChild *pairedChildOf(const PlaylistTracksChildren &pairs, const std::string &format,
                                                std::int64_t folderId)
{
    for (const auto &pair : pairs) {
        if (pair.format == format && pair.folderId == folderId) {
            return &pair;
        }
    }
    return nullptr;
}

// The name Seabass gives the child of a folder named `folderName`.
inline std::string playlistTracksChildName(const std::string &folderName)
{
    return folderName + " tracks";
}

// Whether a pair's ids still name the folder and child Seabass made: the
// folder is still at Engine's playlist path, or the child still has the
// name Seabass gave it under the folder. Ids alone are not enough:
// export.pdb reuses the ids of deleted playlists, and a re-export may
// number them anew, so "child id directly inside folder id" can be some
// other folder's playlist. A pair that does not fit is stale.
inline bool tracksChildFits(const PlaylistTracksChild &pair, const std::string &folderPath,
                            const std::string &folderLeaf, const std::string &childLeaf)
{
    return folderPath == pair.enginePath || childLeaf == playlistTracksChildName(folderLeaf);
}

// #411. A paired child that no longer has the name Seabass gave it: its
// own still, not to be told (a conflict: neither written nor offered as a
// playlist of its own), or no concern of the pairing's.
enum class TracksChildIs { Own, Unsure, NotOurs };

// Why it cannot be told.
enum class TracksChildUnsure {
    ForeignTracks,  // it holds a track Engine's playlist does not
    NoTracks,       // it holds none that would show it
    EngineGone,     // Engine's playlist is gone, nothing to compare with
    Moved,          // the folder or Engine's playlist was renamed or moved
};

// What is known of a child still directly in its folder, renamed.
struct RenamedTracksChild
{
    bool folderAtEnginePath = false;  // at the pairing's enginePath
    bool engineAtPath = false;        // Engine has a playlist there
    bool engineAtFolder = false;      // the paired one, by its id, where the folder is now
    // The path of the paired one, by its id, while something else says it
    // is that one (renamedTracksChildIn()); empty when it is gone.
    std::string engineNow;
    // #420. Where Engine's playlist with the pairing's id is, when nothing
    // says it is the paired one and nothing says another is: it may be that
    // one renamed, or one a new Engine library gave the id to.
    std::string engineMaybe;
    // The playlists inside that one, or inside the paired one while it is
    // not where the folder is.
    std::vector<std::string> engineInside;
    std::size_t tracks = 0;
    std::size_t inEngineAtPath = 0;  // of them, in Engine's playlist at enginePath
    bool sharesHalf = false;         // at least half of them in that playlist, or in the paired one
    // Engine has a playlist where the folder is now, and nothing says it
    // is the paired one: it is compared as a playlist of its own.
    bool anotherAtFolder = false;
    // The paired one is at engineNow, not at the pairing's path: whatever
    // is there took its name.
    bool engineElsewhere = false;
    // Engine has a playlist at the child's own path, and whether its tracks
    // are not the child's.
    bool engineAtChild = false;
    bool engineAtChildDiffers = false;
    // Engine has a playlist where the folder is under another id than the
    // paired one's, whatever it holds and wherever that one is.
    bool otherAtFolder = false;
};

// Whether Engine's playlist was named `name` when it was paired. The path
// is never cut into names (one may hold a "/"), only asked for this one.
inline bool pairedUnderName(const std::string &enginePath, const std::string &name)
{
    return enginePath == name || enginePath.ends_with("/" + name);
}

// A playlist or folder of Engine's, for the facts above.
struct EngineListAt
{
    std::int64_t id = 0;
    std::string path;
    std::string name;
    std::vector<std::string> titles;  // from the top level down
};

// The facts for `pair`, its folder now at `folderPath` and its child at
// `childPath`: `holds` says whether Engine's playlist of that id has the
// child's track with that number, 0 to tracks - 1 (each file once), and
// `sizeOf` how many files that playlist has. An id alone does not say
// that Engine's playlist is the paired one, since a new Engine library
// gives the same ids to other playlists: its path or its name must be the
// pairing's, or its place the folder's, or at least half of the child's
// tracks in it.
template<typename Holds, typename SizeOf>
RenamedTracksChild renamedTracksChildIn(const PlaylistTracksChild &pair, const std::string &folderPath,
                                        const std::string &childPath, const std::vector<EngineListAt> &lists,
                                        std::size_t tracks, const Holds &holds, const SizeOf &sizeOf)
{
    RenamedTracksChild child;
    child.folderAtEnginePath = folderPath == pair.enginePath;
    child.tracks = tracks;
    // Of the child's tracks, how many are in any playlist `which` picks
    // (more than one may be spelled the same).
    const auto shared = [&](const auto &which) {
        std::size_t in = 0;
        for (std::size_t i = 0; i < tracks; ++i) {
            in += std::any_of(lists.begin(), lists.end(), [&](const EngineListAt &l) { return which(l) && holds(l.id, i); }) ? 1 : 0;
        }
        return in;
    };
    const auto half = [tracks](std::size_t in) { return tracks > 0 && in * 2 >= tracks; };
    const auto atPath = [&](const EngineListAt &l) { return l.path == pair.enginePath; };
    child.engineAtPath = std::any_of(lists.begin(), lists.end(), atPath);
    child.inEngineAtPath = child.engineAtPath ? shared(atPath) : 0;
    child.sharesHalf = half(child.inEngineAtPath);
    std::string unproven;
    for (const EngineListAt &list : lists) {
        if (list.path == childPath) {
            child.engineAtChild = true;
            child.engineAtChildDiffers = child.engineAtChildDiffers || sizeOf(list.id) != tracks
                                         || shared([&](const EngineListAt &l) { return l.id == list.id; }) != tracks;
        }
        const bool paired = list.id == pair.engineId;
        const bool atFolder = list.path == folderPath;
        child.otherAtFolder = child.otherAtFolder || (!paired && atFolder);
        if (!paired && (!atFolder || child.folderAtEnginePath)) {
            continue;
        }
        const bool sharing = half(shared([&](const EngineListAt &l) { return l.id == list.id; }));
        if (paired) {
            child.sharesHalf = child.sharesHalf || sharing;
            child.engineAtFolder = atFolder;
            child.engineNow = sharing || atFolder || atPath(list) || pairedUnderName(pair.enginePath, list.name) ? list.path : std::string();
            child.engineElsewhere = !child.engineNow.empty() && !atPath(list);
            unproven = child.engineNow.empty() ? list.path : std::string();
        } else if (!sharing) {
            child.anotherAtFolder = true;
        }
    }
    // The playlist at the pairing's path with half of the tracks is it.
    child.engineMaybe = child.sharesHalf ? std::string() : unproven;
    const std::string &elsewhere = child.engineMaybe.empty() ? child.engineNow : child.engineMaybe;
    const auto holder = std::find_if(lists.begin(), lists.end(), [&](const EngineListAt &l) { return l.id == pair.engineId; });
    if (!elsewhere.empty() && elsewhere != folderPath && holder != lists.end()) {
        for (const EngineListAt &list : lists) {
            if (list.titles.size() > holder->titles.size()
                && std::equal(holder->titles.begin(), holder->titles.end(), list.titles.begin())) {
                child.engineInside.push_back(list.path);
            }
        }
    }
    return child;
}

struct TracksChildVerdict
{
    TracksChildIs is = TracksChildIs::NotOurs;
    TracksChildUnsure why = TracksChildUnsure::ForeignTracks;
};

// Asked only with Engine's playlists read. A folder elsewhere whose child
// has less than half of its tracks in Engine's playlist is a reused id: ids
// are given anew by a re-export, and that playlist is the user's. One track
// in common says nothing: a popular one is in many playlists.
inline TracksChildVerdict judgeRenamedTracksChild(const RenamedTracksChild &child)
{
    if (!child.folderAtEnginePath) {
        return child.engineAtFolder || child.sharesHalf
                   ? TracksChildVerdict{TracksChildIs::Unsure, TracksChildUnsure::Moved}
                   : TracksChildVerdict{};
    }
    if (!child.engineAtPath) {
        return {TracksChildIs::Unsure, child.engineNow.empty() ? TracksChildUnsure::EngineGone : TracksChildUnsure::Moved};
    }
    // Before its tracks: while the paired playlist is somewhere else, the one
    // at the path is another, however many of them it holds.
    if (child.engineElsewhere) {
        return {TracksChildIs::Unsure, TracksChildUnsure::Moved};
    }
    if (child.tracks > 0 && child.inEngineAtPath == child.tracks) {
        return {TracksChildIs::Own};
    }
    return {TracksChildIs::Unsure, child.tracks == 0 ? TracksChildUnsure::NoTracks : TracksChildUnsure::ForeignTracks};
}

// A child that cannot be told, as the scan found it.
struct UnsureTracksChild
{
    std::string format;
    std::string folderPath;
    std::string folderName;
    std::string childPath;
    std::string childName;
    std::string enginePath;
    TracksChildUnsure why = TracksChildUnsure::ForeignTracks;
    std::string engineNow;  // where the paired Engine playlist is now; empty when it is gone
    bool anotherAtFolder = false;  // Engine has another playlist at folderPath
    bool engineAtChild = false;    // and one at childPath,
    bool engineAtChildDiffers = false;  // with other tracks
    std::string engineMaybe;  // Engine's playlist that may be the paired one (#420)
    std::vector<std::string> engineInside;  // the playlists in that one, or in the paired one elsewhere
    bool otherAtFolder = false;  // Engine has another playlist at folderPath, whatever it holds
};

// Where Engine's playlist is that is the paired one or may be, when that is
// not where the folder is; empty otherwise. While it is there, following a
// playlist inside the one makes the other a second time (#420).
inline std::string engineAwayFromFolder(const UnsureTracksChild &child)
{
    const std::string &at = child.engineMaybe.empty() ? child.engineNow : child.engineMaybe;
    return at == child.folderPath ? std::string() : at;
}

// What the fold asks of Engine to find those, and where it lists them.
struct UnsureTracksChildren
{
    // renamedTracksChildIn() for the pair's folder and child, now at the
    // paths given, and the tracks in the child.
    std::function<RenamedTracksChild(const PlaylistTracksChild &, const std::string &folderPath,
                                     const std::string &childPath, const std::vector<const Track *> &)>
        askEngine;
    std::vector<UnsureTracksChild> found;
};

// A node of a Pioneer library's playlist tree, as
// foldTracksChildMemberships() reads it: its id, its spelled path, and
// its titles from the top level down (a title may hold a "/", so the
// path is never cut back into them).
struct TracksChildNode
{
    std::int64_t id = 0;
    std::string path;
    std::vector<std::string> titles;
};

// #361, for a check that compares playlists by path (Library Health's
// playlists that differ): every membership of `tracks` (rows of `format`)
// in a child paired in `pairs` moved to its folder's path, so the child
// is compared with the ONE Engine playlist it stands for and never seen
// as a playlist of its own that Engine would have to make. Matched by the
// child's id in `tree` (that library's playlists); since ids are reused
// on the Pioneer side, only where the child still sits directly in the
// pair's folder and is still Seabass's own: named "<folder> tracks", or,
// renamed, in a folder still at Engine's playlist path and holding only
// tracks `inEngine` finds in that Engine playlist (#392). The writers
// test the same (pairedChildIn()), so what is folded here is what a save
// writes. Ids and the path alone cannot tell a renamed child from a
// playlist of the user's that took its id after a re-export: its tracks
// can. With `unsure`, a child that cannot be told is listed there and
// stays where it is (#411). Returns how many memberships moved.
inline int foldTracksChildMemberships(std::vector<Track> &tracks, const std::string &format,
                                      const PlaylistTracksChildren &pairs, const std::vector<TracksChildNode> &tree,
                                      const std::function<bool(const PlaylistTracksChild &, const Track &)> &inEngine,
                                      UnsureTracksChildren *unsure = nullptr)
{
    const auto nodeOf = [&tree](std::int64_t id) -> const TracksChildNode * {
        const auto at = std::find_if(tree.begin(), tree.end(), [id](const TracksChildNode &n) { return n.id == id; });
        return at == tree.end() ? nullptr : &*at;
    };
    int moved = 0;
    for (const auto &pair : pairs) {
        const TracksChildNode *folder = pair.format == format ? nodeOf(pair.folderId) : nullptr;
        const TracksChildNode *child = folder ? nodeOf(pair.childId) : nullptr;
        if (!child || folder->titles.empty() || child->titles.size() != folder->titles.size() + 1
            || !std::equal(folder->titles.begin(), folder->titles.end(), child->titles.begin())) {
            continue;
        }
        const auto inChild = [&](const PlaylistMembership &membership) {
            return membership.playlistId != 0 && membership.playlistId == static_cast<std::uint32_t>(pair.childId)
                   && membership.name == child->path;  // path-ok: beside the id
        };
        if (child->titles.back() != playlistTracksChildName(folder->titles.back())) {
            std::vector<const Track *> held;
            for (const auto &track : tracks) {
                if (std::any_of(track.playlists.begin(), track.playlists.end(), inChild)) {
                    held.push_back(&track);
                }
            }
            RenamedTracksChild renamed;
            if (unsure) {
                renamed = unsure->askEngine(pair, folder->path, child->path, held);
            } else {
                renamed.folderAtEnginePath = folder->path == pair.enginePath;
                renamed.tracks = held.size();
                renamed.inEngineAtPath = static_cast<std::size_t>(std::count_if(
                    held.begin(), held.end(), [&](const Track *track) { return inEngine && inEngine(pair, *track); }));
                // Tracks in it are in a playlist that is there.
                renamed.engineAtPath = renamed.inEngineAtPath > 0;
            }
            const TracksChildVerdict verdict = judgeRenamedTracksChild(renamed);
            if (unsure && verdict.is == TracksChildIs::Unsure) {
                unsure->found.push_back({format, folder->path, folder->titles.back(), child->path, child->titles.back(),
                                         pair.enginePath, verdict.why, renamed.engineNow, renamed.anotherAtFolder,
                                         renamed.engineAtChild, renamed.engineAtChildDiffers, renamed.engineMaybe,
                                         renamed.engineInside, renamed.otherAtFolder});
            }
            if (verdict.is != TracksChildIs::Own) {
                continue;
            }
        }
        for (auto &track : tracks) {
            for (auto &membership : track.playlists) {
                if (inChild(membership)) {
                    membership.name = folder->path;
                    membership.playlistId = static_cast<std::uint32_t>(pair.folderId);
                    membership.titles = folder->titles;
                    ++moved;
                }
            }
        }
    }
    return moved;
}

}  // namespace seabass::domain
