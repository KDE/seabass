// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <fstream>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <stdexcept>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/engine.hpp>
#include <sqlite3.h>

#include "infrastructure/engine/rekordbox_key_parser.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/sqlite_statement.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/scratch_dir_guard.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::engine
{

namespace fs = std::filesystem;

namespace
{

constexpr int HotCueSlotCount = 8;

djinterop::engine::engine_schema schemaFor(EngineSchemaGeneration generation)
{
    switch (generation) {
    case EngineSchemaGeneration::V1: return djinterop::engine::latest_v1_schema;
    case EngineSchemaGeneration::V2: return djinterop::engine::latest_v2_schema;
    // Not latest_v3_schema (3.0.3, Engine DJ 5.4): 3.0.2 is what a Prime 4
    // took from Create Engine Library on 2026-11-08, a 5.3 player likely
    // refuses 3.0.3, and a 5.4 player updates a 3.0.2 library itself.
    case EngineSchemaGeneration::V3: return djinterop::engine::engine_schema::schema_3_0_2;
    }
    return djinterop::engine::latest_v2_schema;
}

// The rate of the stand-in grid of a track without cues, which is
// self-consistent at any. Never a cue's (#433).
constexpr double DefaultSampleRate = 44100.0;

// Same conversion LibdjinteropEngineCueWriter::writeHotCues() uses,
// duplicated rather than shared: that writer works against an *existing*
// track by reopening the whole database on every call (fine for the
// handful of stragglers Sync/Library Health/Add Cue write one at a time,
// but reopening the entire database once per track for a bulk import of
// an entire library -- confirmed on real data to be well over a thousand
// tracks -- is what actually caused the reported hang: it isn't an
// infinite loop, just an enormous, avoidable amount of per-track I/O
// against what may well be slow removable media). Setting hot_cues/
// main_cue directly on the snapshot before create_track() writes cues as
// part of the same single insert, no reopen at all.
djinterop::pad_color parseColor(const std::string &color)
{
    if (color.size() == 7 && color[0] == '#') {
        auto hexByte = [&](size_t pos) {
            return static_cast<std::uint8_t>(std::stoi(color.substr(pos, 2), nullptr, 16));
        };
        return djinterop::pad_color{hexByte(1), hexByte(3), hexByte(5), 0xFF};
    }
    return djinterop::pad_color{};
}

// Returns the number of cues actually represented in the snapshot (hot
// cue slots filled, plus one if a memory cue was set) -- not simply
// cues.size(), since Engine has exactly one memory-style cue slot, so
// all but the earliest memory cue are unavoidably lost in this
// direction (see libdjinterop_engine_cue_writer.cpp's own comment).
//
// `shiftMs` is the file's lead-in shift (#50, engine_cue_timeline.hpp):
// the cues arrive on rekordbox's timeline and are written on Engine's,
// by LibdjinteropEngineCueWriter's rule: a hot cue clamped at the start,
// a loop's start clamped and its end kept, a memory cue or a loop the
// shift leaves nothing of left out and counted in `result`.
//
// `sampleRate` is the file's own (resolveSampleRate): Engine stores a cue
// as a sample offset at the track's real rate, and so do its reader and
// LibdjinteropEngineCueWriter.
int applyCuesToSnapshot(djinterop::track_snapshot &snapshot, const std::vector<domain::CuePoint> &cues,
                        double shiftMs, double sampleRate, EngineLibraryCreationResult &result)
{
    if (cues.empty()) {
        return 0;
    }
    const auto toSamples = [shiftMs, sampleRate](double rekordboxMs) {
        return std::max(0.0, (rekordboxMs - shiftMs) / 1000.0 * sampleRate);
    };
    std::vector<std::optional<djinterop::hot_cue>> slots(HotCueSlotCount);
    // Engine keeps hot LOOPS in a separate 8-slot array, and a loop
    // written as a hot cue loses its out point and stops being a loop.
    // This built only the hot-cue array, so every rekordbox hot loop
    // came out of Create Engine Library as an ordinary pad -- and was
    // counted in cuesCopied, so the summary said it had been carried
    // over. LibdjinteropEngineCueWriter, in the file next door, has
    // routed isLoop to set_loops() all along: the two Engine write paths
    // disagreed, and this is the one that loses them.
    std::vector<std::optional<djinterop::loop>> loopSlots(HotCueSlotCount);
    std::optional<double> earliestMemoryCueMs;
    int hotCuesSet = 0;
    for (const auto &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Memory) {
            // The earliest Engine can hold: a cue at 0:00, or one the
            // shift puts at or before Engine's 0, would be the "no main
            // cue" offset and take the place of a later one that can be
            // kept.
            if (!domain::engineCanHoldMemoryCue(cue)) {
                continue;
            }
            if (cue.positionMs - shiftMs <= 0.0) {
                ++result.memoryCuesDroppedByLeadInShift;
                continue;
            }
            if (!earliestMemoryCueMs || cue.positionMs < *earliestMemoryCueMs) {
                earliestMemoryCueMs = cue.positionMs;
            }
            continue;
        }
        int slot = cue.hotCueNumber - 1;
        if (slot < 0 || slot >= HotCueSlotCount) {
            continue;
        }
        double sampleOffset = toSamples(cue.positionMs);
        if (cue.isLoop) {
            const double endOffset = toSamples(cue.loopEndMs);
            if (endOffset <= sampleOffset && cue.loopEndMs > cue.positionMs) {
                ++result.loopsDroppedByLeadInShift;
                continue;
            }
            loopSlots[static_cast<size_t>(slot)] =
                djinterop::loop{engineCueLabel(cue.comment), sampleOffset, endOffset, parseColor(cue.color)};
        } else {
            slots[static_cast<size_t>(slot)] = djinterop::hot_cue{engineCueLabel(cue.comment), sampleOffset, parseColor(cue.color)};
        }
        hotCuesSet++;
    }
    snapshot.hot_cues = std::move(slots);
    snapshot.loops = std::move(loopSlots);
    if (earliestMemoryCueMs) {
        snapshot.main_cue = toSamples(*earliestMemoryCueMs);
    }
    return hotCuesSet + (earliestMemoryCueMs ? 1 : 0);
}

// One track's place in one playlist: where it sits, and the row that was
// created for it. Held until every track exists, because a playlist can
// only be filled with tracks the database already has.
struct PlaylistMember
{
    int position = -1;
    djinterop::track track;
    // How the track is named in a report, taken from the source track while
    // it is in hand (#339): its title, or its file name when it has none.
    std::string title;
    std::string artist;
};

// Memberships that name a playlist the source's tree does not have (id 0,
// or an id that is no node), keyed by the membership's own (playlist id,
// name): two unknown ids with no name, or the same name, are two playlists,
// not one (#326). Their tracks are in the library; the playlist cannot be
// placed, and is said so.
using UnplacedPlaylists = std::set<std::pair<std::uint32_t, std::string>>;

// Keyed by the source playlist's own id (PlaylistMembership::playlistId),
// never by a spelled path: two source playlists can share one path, and
// only the id says which of them a membership means.
using PlaylistMembers = std::map<std::uint32_t, std::vector<PlaylistMember>>;

// Rebuilds the source's playlist tree in the new library, from the source
// tree's own nodes (ids and parents) rather than from joined path strings:
// a path is an ambiguous identifier (two nodes can share one, and a "/"
// inside a name is part of the name, not a folder chain), while the id
// and parentId are not.
//
// Each node is created once, keyed by its source id, under the Engine
// playlist made for its parent node. Engine models folders and playlists
// with the same Playlist table, so a folder is simply a playlist with
// children.
//
// Names are copied as they are where Engine allows them. Where it does
// not, the node is created under a changed name and the change is named in
// result.playlistsRenamed, so nothing in it is lost: a second sibling of
// one name becomes "Name (2)" (the first free number), a ";" becomes ","
// and an empty name "Untitled playlist" ("Untitled folder" for a folder).
//
// Only a node that has no place to go (its parent is not in the tree, it
// sits inside itself, or its folder was not created) or that Engine
// refuses for a reason not foreseen here is left out. It is not moved to
// the top level, and is spelled into result.playlistsNotCreated: no silent
// drop. The tracks themselves are already in and playable regardless.
//
// Order matters to a DJ: a playlist is not a set. Tracks go in by the
// position the source recorded, and anything the reader could not place
// (position -1) keeps its encounter order at the end rather than being
// dropped or silently sorted somewhere arbitrary.
//
// Returns how many playlists were created, folders included.
int createPlaylists(djinterop::database &db, const std::vector<domain::PlaylistInfo> &tree,
                    const PlaylistMembers &members, const UnplacedPlaylists &unplaced,
                    application::ProgressReporter &reporter,
                    const application::CancellationToken &cancel, EngineLibraryCreationResult &result)
{
    if (tree.empty() && members.empty() && unplaced.empty()) {
        return 0;
    }
    reporter.start("Creating playlists", tree.size() + members.size());

    std::map<std::uint32_t, const domain::PlaylistInfo *> nodeById;
    for (const domain::PlaylistInfo &node : tree) {
        nodeById.emplace(node.id, &node);
    }

    // The node's spelled path, for the report only, never used to build
    // anything. Walks the parents like the reader's own playlistPath.
    const std::function<std::string(std::uint32_t)> spelled = [&](std::uint32_t id) {
        std::vector<std::string> parts;
        std::uint32_t current = id;
        bool whole = true;
        for (int guard = 0; current != 0; ++guard) {
            const auto it = nodeById.find(current);
            if (it == nodeById.end() || guard >= 64) {
                whole = false;  // a parent the tree lacks, or a cycle
                break;
            }
            parts.push_back(it->second->name);
            current = it->second->parentId;
        }
        if (!whole) {
            // A partial chain would name the wrong playlist: use the path
            // the reader spelled for the node itself.
            const auto self = nodeById.find(id);
            if (self != nodeById.end() && !self->second->path.empty()) {
                return self->second->path;
            }
        }
        std::reverse(parts.begin(), parts.end());
        std::string path;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i != 0) {
                path += "/";
            }
            path += parts[i];
        }
        return path;
    };

    // Nodes that sit inside themselves: walking up from them comes back to
    // them (a node that is its own parent included). Their descendants are
    // not on the cycle; they are left out because their folder is.
    std::set<std::uint32_t> inCycle;
    for (const domain::PlaylistInfo &node : tree) {
        std::set<std::uint32_t> seen;
        std::uint32_t current = node.id;
        while (current != 0 && seen.insert(current).second) {
            const auto it = nodeById.find(current);
            if (it == nodeById.end()) {
                break;
            }
            current = it->second->parentId;
        }
        if (current == node.id) {
            inCycle.insert(node.id);
        }
    }

    // A name as Engine can hold it: Engine takes no ";" and no empty name.
    const auto acceptable = [](const domain::PlaylistInfo &node) {
        if (node.name.empty()) {
            return std::string(node.folder ? "Untitled folder" : "Untitled playlist");
        }
        std::string name = node.name;
        std::replace(name.begin(), name.end(), ';', ',');
        return name;
    };
    // Every name a source node keeps as it is, per parent: a changed name
    // never takes one of these, so a sibling really called "Twin (2)" keeps
    // its own name.
    std::set<std::pair<std::uint32_t, std::string>> ownNames;
    for (const domain::PlaylistInfo &node : tree) {
        if (acceptable(node) == node.name) {
            ownNames.insert({node.parentId, node.name});
        }
    }

    std::map<std::uint32_t, djinterop::playlist> made;    // source id -> Engine playlist
    std::map<std::uint32_t, PlaylistNotCreated> refused;  // source id -> why not
    std::set<std::pair<std::uint32_t, std::string>> taken;  // (parent id, name) already made
    std::set<std::uint32_t> visiting;                     // a second guard against a cycle

    // Creates the node `id`, and every ancestor above it, once.
    const std::function<std::optional<djinterop::playlist>(std::uint32_t)> ensure =
        [&](std::uint32_t id) -> std::optional<djinterop::playlist> {
        if (const auto it = made.find(id); it != made.end()) {
            return it->second;
        }
        const auto nodeIt = nodeById.find(id);
        if (refused.count(id) != 0 || nodeIt == nodeById.end()) {
            return std::nullopt;
        }
        const auto refuse = [&](PlaylistNotCreatedWhy why) -> std::optional<djinterop::playlist> {
            visiting.erase(id);
            refused.emplace(id, PlaylistNotCreated{spelled(id), why});
            return std::nullopt;
        };
        if (inCycle.count(id) != 0 || !visiting.insert(id).second) {
            return refuse(PlaylistNotCreatedWhy::InParentCycle);
        }
        const domain::PlaylistInfo &node = *nodeIt->second;

        std::optional<djinterop::playlist> parent;
        if (node.parentId != 0) {
            if (nodeById.count(node.parentId) == 0) {
                return refuse(PlaylistNotCreatedWhy::ParentNotInSource);
            }
            parent = ensure(node.parentId);
            if (!parent) {
                // The parent could not be created, so this node has no
                // place to go: not created, and not silently moved to the
                // top level either.
                return refuse(PlaylistNotCreatedWhy::FolderNotCreated);
            }
        }

        // The name Engine can hold, and free among the siblings made so far.
        const std::string base = acceptable(node);
        const auto isFree = [&](const std::string &name) {
            return taken.count({node.parentId, name}) == 0
                   && (name == node.name || ownNames.count({node.parentId, name}) == 0);
        };
        std::string name = base;
        for (int n = 2; !isFree(name); ++n) {
            name = base + " (" + std::to_string(n) + ")";
        }

        try {
            djinterop::playlist playlist =
                parent ? parent->create_sub_playlist(name) : db.create_root_playlist(name);
            visiting.erase(id);
            taken.insert({node.parentId, name});
            made.emplace(id, playlist);
            if (name != node.name) {
                PlaylistRenamed renamed;
                renamed.path = spelled(id);
                renamed.folderPath = node.parentId != 0 ? spelled(node.parentId) : std::string();
                renamed.newName = name;
                renamed.folder = node.folder;
                renamed.unnamed = node.name.empty();
                renamed.semicolon = node.name.find(';') != std::string::npos;
                renamed.sameNameInFolder = name != base;
                result.playlistsRenamed.push_back(std::move(renamed));
            }
            return playlist;
        } catch (const djinterop::unsupported_operation &) {
            // Engine 1.x has no folders: libdjinterop refuses every
            // sub-playlist there. Said plainly, and not flattened.
            return refuse(PlaylistNotCreatedWhy::NoFoldersInThisEngine);
        } catch (const std::exception &) {
            // Engine refused it for a reason not foreseen above: that costs
            // this one node (and its children), not the whole library.
            return refuse(PlaylistNotCreatedWhy::CreateFailed);
        }
    };

    // Siblings are created in the order the source lists them (sortOrder,
    // then id), parents before children, so Engine's own sibling list
    // (appended to on each create) comes out in that order. Walked from the
    // top; nodes the walk does not reach (a parent the tree lacks, a cycle)
    // follow in id order and are refused by ensure() with their reason.
    std::map<std::uint32_t, std::vector<const domain::PlaylistInfo *>> childrenOf;
    for (const domain::PlaylistInfo &node : tree) {
        childrenOf[node.parentId].push_back(&node);
    }
    for (auto &[parent, children] : childrenOf) {
        std::stable_sort(children.begin(), children.end(),
                         [](const domain::PlaylistInfo *a, const domain::PlaylistInfo *b) {
                             return std::tie(a->sortOrder, a->id) < std::tie(b->sortOrder, b->id);
                         });
    }
    std::vector<const domain::PlaylistInfo *> wanted;
    std::set<std::uint32_t> queued;
    const std::function<void(std::uint32_t)> walk = [&](std::uint32_t parent) {
        const auto it = childrenOf.find(parent);
        if (it == childrenOf.end()) {
            return;
        }
        for (const domain::PlaylistInfo *node : it->second) {
            if (!queued.insert(node->id).second) {
                continue;
            }
            wanted.push_back(node);
            walk(node->id);
        }
    };
    walk(0);
    for (const domain::PlaylistInfo &node : tree) {
        if (queued.insert(node.id).second) {
            wanted.push_back(&node);
        }
    }

    size_t done = 0;
    for (const domain::PlaylistInfo *node : wanted) {
        if (cancel.cancelled()) {
            break;
        }
        ensure(node->id);
        reporter.tick(++done);
    }

    // (source playlist id, Engine track id) -> its entry in
    // result.playlistEntriesNotAdded, so repeats of one track add up.
    std::map<std::pair<std::uint32_t, std::int64_t>, std::size_t> duplicateIndex;
    // source playlist id -> its "could not be added" entry, one per playlist
    std::map<std::uint32_t, std::size_t> failureIndex;
    // source playlist id -> its "playlist not created" entry, one per playlist
    std::map<std::uint32_t, std::size_t> notCreatedIndex;
    // (source playlist id, Engine track id) already named there: a track the
    // source lists twice in such a playlist is one track left out, not two.
    std::set<std::pair<std::uint32_t, std::int64_t>> notCreatedTracks;
    for (const auto &[id, entries] : members) {
        if (cancel.cancelled()) {
            break;
        }
        const auto playlist = made.find(id);
        if (playlist != made.end()) {
            // The playlist was made: add its tracks at the positions the
            // source recorded.
            std::vector<PlaylistMember> ordered = entries;
            std::stable_sort(ordered.begin(), ordered.end(), [](const PlaylistMember &a, const PlaylistMember &b) {
                const bool aPlaced = a.position >= 0;
                const bool bPlaced = b.position >= 0;
                if (aPlaced != bPlaced) {
                    return aPlaced;  // unplaced tracks go last, in encounter order
                }
                return aPlaced ? a.position < b.position : false;
            });
            for (const PlaylistMember &member : ordered) {
                try {
                    playlist->second.add_track_back(member.track);
                } catch (const djinterop::track_already_in_playlist &) {
                    // Engine keeps one entry per track in a playlist and
                    // refuses the source's extra ones. Counted per track,
                    // so a track listed three times is one sentence, not
                    // two (#339).
                    const std::pair<std::uint32_t, std::int64_t> key{id, member.track.id()};
                    const auto seen = duplicateIndex.find(key);
                    if (seen != duplicateIndex.end()) {
                        ++result.playlistEntriesNotAdded[seen->second].extraCopies;
                    } else {
                        PlaylistEntryNotAdded notAdded;
                        notAdded.playlistPath = spelled(id);
                        notAdded.trackTitle = member.title;
                        notAdded.artist = member.artist;
                        notAdded.extraCopies = 1;
                        duplicateIndex.emplace(key, result.playlistEntriesNotAdded.size());
                        result.playlistEntriesNotAdded.push_back(std::move(notAdded));
                    }
                } catch (const std::exception &e) {
                    // Any other refusal is one missing entry, not a failed
                    // build. Counted per playlist and said in a calm sentence that
                    // quotes the first refusal; every refusal's text goes to
                    // the log through the reporter.
                    reporter.warn("Engine library: could not add \"" + member.title + "\" to playlist " + spelled(id)
                                  + ": " + e.what());
                    const auto seen = failureIndex.find(id);
                    if (seen != failureIndex.end()) {
                        PlaylistEntryNotAdded &existing = result.playlistEntriesNotAdded[seen->second];
                        ++existing.failedTracks;
                        if (existing.failedExamples.size() < 3) {
                            existing.failedExamples.push_back(member.title);
                        }
                    } else {
                        PlaylistEntryNotAdded notAdded;
                        notAdded.playlistPath = spelled(id);
                        notAdded.failedTracks = 1;
                        notAdded.failedExamples.push_back(member.title);
                        notAdded.failedReason = e.what();
                        while (!notAdded.failedReason.empty()
                               && (notAdded.failedReason.back() == '.' || notAdded.failedReason.back() == ' ')) {
                            notAdded.failedReason.pop_back();
                        }
                        failureIndex.emplace(id, result.playlistEntriesNotAdded.size());
                        result.playlistEntriesNotAdded.push_back(std::move(notAdded));
                    }
                }
            }
        } else {
            // The playlist was not created, named in playlistsNotCreated
            // below, so its tracks have no place to go. They are named
            // here with their playlist too, not dropped without a word
            // (#336); the tracks themselves stay in the library.
            const auto refusedIt = refused.find(id);
            const PlaylistNotCreatedWhy why =
                refusedIt != refused.end() ? refusedIt->second.why : PlaylistNotCreatedWhy::CreateFailed;
            for (const PlaylistMember &member : entries) {
                if (!notCreatedTracks.insert({id, member.track.id()}).second) {
                    continue;
                }
                const auto seen = notCreatedIndex.find(id);
                if (seen != notCreatedIndex.end()) {
                    PlaylistEntryNotAdded &existing = result.playlistEntriesNotAdded[seen->second];
                    ++existing.failedTracks;
                    if (existing.failedExamples.size() < 3) {
                        existing.failedExamples.push_back(member.title);
                    }
                } else {
                    PlaylistEntryNotAdded notAdded;
                    notAdded.playlistPath = spelled(id);
                    notAdded.playlistNotCreated = true;
                    notAdded.notCreatedWhy = why;
                    notAdded.failedTracks = 1;
                    notAdded.failedExamples.push_back(member.title);
                    notCreatedIndex.emplace(id, result.playlistEntriesNotAdded.size());
                    result.playlistEntriesNotAdded.push_back(std::move(notAdded));
                    if (refusedIt != refused.end()) {
                        refusedIt->second.tracksNamed = true;
                    }
                }
            }
        }
        reporter.tick(++done);
    }
    reporter.finish();

    for (const auto &[id, entry] : refused) {
        result.playlistsNotCreated.push_back(entry);
    }
    for (const auto &key : unplaced) {
        const std::string &name = key.second;
        result.playlistsNotCreated.push_back({name.empty() ? std::string("a playlist without a name") : name,
                                              PlaylistNotCreatedWhy::NotInSourceTree});
    }
    return static_cast<int>(made.size());
}

// Where libdjinterop put the database: the 1.x generation keeps m.db at
// the library root, 2.x and 3.x under Database2. Empty if neither is
// there.
std::filesystem::path engineDatabaseFile(const std::filesystem::path &databaseDirectory)
{
    std::error_code ec;
    std::filesystem::path candidate = databaseDirectory / "Database2" / "m.db";
    if (std::filesystem::exists(candidate, ec)) {
        return candidate;
    }
    candidate = databaseDirectory / "m.db";
    if (std::filesystem::exists(candidate, ec)) {
        return candidate;
    }
    return {};
}

// base64url, unpadded -- how Engine spells a hash when it becomes a file
// name under Artwork/.
std::string base64Url(std::span<const std::uint8_t> bytes)
{
    static constexpr char Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const std::uint32_t triple = (bytes[i] << 16) | (bytes[i + 1] << 8) | bytes[i + 2];
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
        out += Alphabet[(triple >> 6) & 0x3F];
        out += Alphabet[triple & 0x3F];
    }
    if (i + 1 == bytes.size()) {
        const std::uint32_t triple = bytes[i] << 16;
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
    } else if (i + 2 == bytes.size()) {
        const std::uint32_t triple = (bytes[i] << 16) | (bytes[i + 1] << 8);
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
        out += Alphabet[(triple >> 6) & 0x3F];
    }
    return out;
}

// Gives the new library its cover art, the way Engine itself stores it.
//
// Engine does not embed artwork in the database. Its AlbumArt row carries
// a 20-byte hash as a blob, and the image lives at
// "Artwork/<that hash, base64url>.jpg" inside the library: on a
// Denon-written stick every one of the 87 files under Artwork/ is named
// by exactly that encoding of its row's hash. (The same table also holds
// rows whose "hash" is really an "image://fileart//<absolute path>"
// string left over from an import; not one track on that stick points at
// one, so they are bookkeeping, and an absolute path with a mount point
// in it would not survive being plugged into a different machine
// anyway.)
//
// libdjinterop cannot do any of this -- its album_art API is unfinished
// and track_snapshot has no artwork field at all -- so it is plain SQL
// plus a file copy, against the scratch build.
//
// The source is whatever the rekordbox side already resolved for each
// track, which is a file sitting on the same stick. One image usually
// covers a whole album, so images are written once per distinct hash and
// the rows share it.
//
// Returns how many tracks ended up with art, or -1 if the database could
// not be opened at all. An individual unreadable image is skipped: art is
// the least important thing here, and losing one cover is not worth
// failing a library whose tracks are otherwise ready to play.
// Which spelling of Track's album-art column this database uses.
//
// V1 libraries declare [idAlbumArt]; 2.x and 3.x renamed it to
// albumArtId. Writing the 2.x name at a V1 library threw into the
// per-track catch below, so the image was copied and the AlbumArt row
// inserted while nothing was ever pointed at it -- covers under
// Artwork/ that no track referenced, orphan rows, and a count of zero
// that read as "this library had no art".
//
// Asked of the database rather than derived from the generation the
// caller asked for, so a library made by anything else still gets
// pointed at correctly. Empty when Track has neither, which means: do
// not write.
std::string albumArtColumnName(sqlite3 *db)
{
    try {
        local::Statement columns(db, "PRAGMA table_info(Track);", "Engine library creator");
        while (columns.step()) {
            const std::string name = columns.columnText(1);
            if (name == "albumArtId" || name == "idAlbumArt") {
                return name;
            }
        }
    } catch (const std::exception &) {
        return {};
    }
    return {};
}

int copyArtworkInto(const std::filesystem::path &databaseDirectory,
                     const std::map<std::string, std::string> &artworkByTrackPath,
                     std::vector<std::string> &notReadWhole)
{
    if (artworkByTrackPath.empty()) {
        return 0;
    }
    const std::filesystem::path databaseFile = engineDatabaseFile(databaseDirectory);
    if (databaseFile.empty()) {
        return -1;
    }
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(databaseFile).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }

    const std::filesystem::path artworkDir = databaseDirectory / "Artwork";
    std::error_code ec;
    std::filesystem::create_directories(artworkDir, ec);

    // Every -1 below leaves the database with no AlbumArt rows, and the
    // images this function has already written are then files nothing
    // points at. The caller copies the whole scratch tree to the stick
    // regardless, so without this they travel there as orphans while the
    // count says 0 covers: space taken on the stick that no player and
    // no cleanup in this app would ever account for. Emptied rather than
    // removed, so the library keeps the directory it is supposed to have.
    const auto giveUp = [&](sqlite3 *handle) {
        sqlite3_close(handle);
        std::error_code cleanupEc;
        std::filesystem::remove_all(artworkDir, cleanupEc);
        std::filesystem::create_directories(artworkDir, cleanupEc);
        return -1;
    };

    const std::string albumArtColumn = albumArtColumnName(db);
    if (albumArtColumn.empty()) {
        return giveUp(db);
    }
    const std::string pointStatement = "UPDATE Track SET " + albumArtColumn + " = ? WHERE path = ?;";

    std::map<std::string, std::int64_t> albumArtIdBySource;  // source image -> row it got
    int given = 0;
    // Checked, both ends. A BEGIN that does not take means every write
    // below autocommits, and a COMMIT that fails means none of them
    // landed -- either way the count returned would describe a database
    // that does not exist.
    if (sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return giveUp(db);
    }
    for (const auto &[trackPath, source] : artworkByTrackPath) {
        std::int64_t albumArtId = 0;
        if (auto seen = albumArtIdBySource.find(source); seen != albumArtIdBySource.end()) {
            albumArtId = seen->second;
        } else {
            // A cover that does not read whole is left out as one that
            // does not open is: part of it would go onto the stick under
            // the hash of that part (#296). Unlike one that is missing,
            // it is named: the stick or disk it is on may be failing.
            bool opened = false;
            const std::optional<std::string> whole = readWholeFile(pathFromUtf8(source), nullptr, &opened);
            if (!whole) {
                if (opened && std::find(notReadWhole.begin(), notReadWhole.end(), source) == notReadWhole.end()) {
                    notReadWhole.push_back(source);
                }
                continue;
            }
            const std::string &bytes = *whole;
            if (bytes.empty()) {
                continue;
            }
            // 20 bytes, because that is the width Engine's own rows use.
            const auto full = hashing::Sha256::of(std::as_bytes(std::span(bytes)));
            const std::span<const std::uint8_t> shortened(full.data(), 20);
            const std::string name = base64Url(shortened);
            // From the bytes, never from the source's name. Engine looks
            // for "<hash>.jpg", ".jpeg" or ".png" exactly, so a source
            // called a5_m.PNG or cover.webp was written under a name no
            // player looks for while the track was still counted as
            // given. Empty means neither JPEG nor PNG: skip it rather
            // than name a file we cannot promise a player reads. Same
            // rule the repair path uses, and now literally the same
            // function.
            const std::string extension = extensionForImage(bytes);
            if (extension.empty()) {
                continue;
            }

            std::ofstream copy(artworkDir / pathFromUtf8(name + extension), std::ios::binary);
            if (!copy) {
                continue;
            }
            copy.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            copy.close();

            try {
                local::Statement insert(db, "INSERT INTO AlbumArt (hash, albumArt) VALUES (?, NULL);",
                                         "Engine library creator");
                // A blob, which is how Engine's own rows store it -- not
                // text, even though the column is declared TEXT.
                insert.bindBlob(1, std::string(reinterpret_cast<const char *>(shortened.data()), shortened.size()));
                insert.run();
            } catch (const std::exception &) {
                continue;
            }
            albumArtId = sqlite3_last_insert_rowid(db);
            albumArtIdBySource.insert({source, albumArtId});
        }

        // The path is what identifies the row: it is unique by schema
        // constraint, and it is what was just written for this track.
        try {
            local::Statement point(db, pointStatement.c_str(), "Engine library creator");
            point.bindInt64(1, albumArtId);
            point.bind(2, trackPath);
            point.run();
            if (sqlite3_changes(db) > 0) {
                ++given;
            }
        } catch (const std::exception &) {
            continue;
        }
    }
    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        // The scratch build lives in /tmp, which is tmpfs here, so "the
        // volume filled" is not hypothetical. Reporting `given` after a
        // failed commit would claim art that is in no database, with the
        // image files sitting on the stick regardless.
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        return giveUp(db);
    }
    sqlite3_close(db);
    return given;
}

// Hands the waveform to the player, by leaving the tracks looking
// exactly like the ones Engine's own rekordbox import leaves behind.
//
// This project has no rekordbox->Engine waveform conversion, so every
// track it creates reaches the stick without one. libdjinterop writes a
// PerformanceData row for each track anyway and marks it analysed
// (v3/track_impl.cpp hard-codes is_analyzed = true), so the player
// believes the analysis is already done, never runs its own, and shows
// an empty waveform for ever. That is the whole reason a created
// library plays fine but draws nothing.
//
// A Denon-written stick shows what the other state looks like: of its
// 1566 tracks, 1219 are imported-but-not-yet-analysed, and every one of
// them has isAnalyzed = 0 with NULL in trackData, overviewWaveFormData
// and beatData, while quickCues and loops still carry the cues the
// import brought over. The remaining 347 have been analysed on the
// device and have all three columns filled in. So the player treats
// that combination as work still to do, and it keeps the cues.
//
// The beatgrid goes with them, because it lives in beatData. The player
// recomputes it while analysing, as it does for its own imports, and
// ours was only ever a two-point approximation from BPM and duration
// anyway. Everything the player cannot derive stays where it is: title,
// artist, bpm, key, rating, length and the cues.
//
// This project can now convert rekordbox's grid and waveform (Create
// Engine Library with Preferences' switches on). That runs after this
// pass, as create()'s beforeCopy step, on rows in exactly the state this
// leaves them, and completes the ones it can; this pass stays
// unconditional.
//
// Returns the number of tracks handed over, or -1 if the database could
// not be opened. A failure costs the waveform display and nothing else,
// so it is reported as a count rather than as an error, the same way
// cover art is.
int markTracksForDeviceAnalysis(const std::filesystem::path &databaseDirectory)
{
    const std::filesystem::path databaseFile = engineDatabaseFile(databaseDirectory);
    if (databaseFile.empty()) {
        return -1;
    }
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(databaseFile).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    const auto run = [db](const char *sql) {
        return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    };

    // 2.x and 3.x only. A 1.x library keeps its performance data -- the
    // flag included -- in a second database file beside this one, and no
    // 1.x hardware has been available to check what a track waiting for
    // analysis looks like there, so those libraries are left exactly as
    // libdjinterop wrote them.
    //
    // Prepared by hand rather than through local::Statement: that one
    // throws when a statement will not prepare, and an exception leaving
    // here would close nothing and turn a missing waveform into a failed
    // creation with nothing copied to the stick -- the opposite of what
    // this function promises.
    bool v2OrLater = false;
    {
        sqlite3_stmt *shape = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM pragma_table_info('Track') WHERE name = 'isAnalyzed';",
                                -1, &shape, nullptr)
                == SQLITE_OK
            && sqlite3_step(shape) == SQLITE_ROW) {
            v2OrLater = sqlite3_column_int(shape, 0) == 1;
        }
        sqlite3_finalize(shape);
    }
    if (!v2OrLater) {
        sqlite3_close(db);
        return 0;
    }

    // The blobs first: a track that is already marked unanalysed while
    // still carrying analysis data would be the one state the player has
    // never been observed in.
    int marked = -1;
    if (run("BEGIN;") &&
        run("UPDATE PerformanceData SET trackData = NULL, overviewWaveFormData = NULL, "
            "beatData = NULL;") &&
        run("UPDATE Track SET isAnalyzed = 0;")) {
        marked = sqlite3_changes(db);
        if (!run("COMMIT;")) {
            marked = -1;
        }
    }
    if (marked < 0) {
        run("ROLLBACK;");
    }
    sqlite3_close(db);
    return marked;
}

// Refuses to go any further if the Information row is not where Engine
// keeps it: exactly one row, at id 1.
//
// That table is the first thing anything reading an Engine library looks
// at -- it is where the schema version lives, and libdjinterop's own
// detect_schema() reads it. Every library Engine itself writes holds one
// row there, at id 1: confirmed against a Denon-written stick and
// against the database a Prime 4 creates for itself. A Prime 4 given a
// library whose row sat at id 2 called the stick corrupt and replaced
// m.db with an empty database of its own, discarding every track.
//
// This used to correct the row as well, because libdjinterop's 3.0.2
// creator seeded the table's AUTOINCREMENT counter before inserting into
// it and landed the row at id 2. That is fixed upstream (xsco/libdjinterop
// 17ea4f70, "Create the Engine 3.0.2 Information row at id 1") and the
// vendored checkout carries the fix, so the correction is gone. The check
// stays: it costs one query, and it is the last thing standing between a
// library the player would refuse and a stick.
//
// Done with plain SQL because the id is not part of any public API. Runs
// against the scratch copy, before a single byte is written to the
// destination.
//
// Returns an error message, or an empty string when the row is where it
// belongs.
std::string verifyInformationRowAtIdOne(const std::filesystem::path &databaseDirectory)
{
    const std::filesystem::path databaseFile = engineDatabaseFile(databaseDirectory);
    if (databaseFile.empty()) {
        return "the new Engine database was not written where it was expected.";
    }
    // Read-only (readEngineInformation): a wrong path must fail rather
    // than leave a stray empty database behind for the copy to carry onto
    // the stick. Its error carries SQLite's own words: a missing
    // Information table is exactly the corruption this guard exists to
    // catch, and "no such table: Information" is the whole diagnosis.
    std::string why;
    const std::optional<EngineInformationRows> information = readEngineInformation(pathToUtf8(databaseFile), &why);
    if (!information) {
        return "could not read back the new Engine database's Information row: " + why;
    }
    if (information->ids.size() == 1 && information->ids.front() == 1) {
        return {};
    }
    return "the new Engine database has " + std::to_string(information->ids.size())
        + " Information row(s), the first at id "
        + std::to_string(information->ids.empty() ? 0 : information->ids.front())
        + ". Engine expects exactly one, at id 1.";
}

// The rate a track's cues and stand-in grid are counted in: an MP3's
// own frame header when its lead-in was read, else what `source` says
// for the file, else the start of the file, else none. Every cue written
// at 44.1 kHz on a 48 kHz file landed 8 % early on a Prime 4. A source
// that throws (other than a cancel) or answers zero or worse cannot say,
// as for the reader.
std::optional<double> resolveSampleRate(const std::string &filePath, const std::optional<domain::Mp3LeadIn> &leadIn,
                         const EngineLibraryCreator::SampleRateSource &source)
{
    if (leadIn && leadIn->sampleRate > 0) {
        return leadIn->sampleRate;
    }
    if (source) {
        std::optional<double> rate;
        try {
            rate = source(filePath);
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &) {
            rate.reset();
        }
        if (rate && std::isfinite(*rate) && *rate > 0.0) {
            return *rate;
        }
    }
    const std::optional<int> rate = audio::sampleRateOfTrack(filePath);
    return rate && *rate > 0 ? std::optional<double>(*rate) : std::nullopt;
}

// The scratch library onto `destination`, the database files last: every
// other file (cover art, overview files) is on the stick before a database
// that names it. A copy that fails part way then leaves, at worst, files
// no database names yet, never a row flagged analysed whose overview file
// is missing.
//
// Reported as "Copying to stick" in bytes, ticked as they are written. The
// target is flushed every CopyFlushWindow bytes and once at the end, so the
// bar runs at most one window ahead of what the stick holds, it reaches
// its count only once all of it is there, and the speed it sends is of
// bytes the stick took, not of bytes the page cache took in a moment.
// Where no flush is offered (Windows) no speed is sent.
constexpr std::uintmax_t CopyFlushWindow = std::uintmax_t{16} << 20;
constexpr std::size_t CopyChunk = std::size_t{1} << 20;

// What the system said about a failed call, as " (...)", or nothing when
// it said nothing.
std::string systemSaid(int error)
{
    return error == 0 ? std::string() : " (" + std::generic_category().message(error) + ")";
}

// Why a write onto the stick failed, and what to do about it, from what
// the system said (`error`, 0 when it said nothing). The caller takes
// back the files this copy made, so nothing is in the way of a retry.
[[noreturn]] void throwCopyFailed(const fs::path &to, int error)
{
    std::string message = "Could not copy the new library onto the stick: writing " + pathToUtf8(to) + " failed";
    if (error == ENOSPC) {
        message += ", because the stick is full. Free some space on it, then try again.";
    } else {
        message += systemSaid(error)
                   + ". The stick may be full or unplugged. Free some space on it or plug it in again, then try "
                     "again.";
    }
    throw std::runtime_error(message);
}

// Why a folder of the new library could not be made on the stick, and
// what to do about it.
[[noreturn]] void throwFolderFailed(const fs::path &folder, const std::error_code &error)
{
    std::string message = "Could not copy the new library onto the stick: making the folder " + pathToUtf8(folder)
                          + " failed";
    if (error == std::errc::no_space_on_device) {
        message += ", because the stick is full. Free some space on it, then try again.";
    } else if (error == std::errc::permission_denied || error == std::errc::read_only_file_system
               || error == std::errc::operation_not_permitted) {
        message += " (" + error.message()
                   + "). The stick may be write protected. Check that it can be written to, then try again.";
    } else {
        message += (error ? " (" + error.message() + ")" : std::string())
                   + ". The stick may be full or unplugged. Free some space on it or plug it in again, then try "
                     "again.";
    }
    throw std::runtime_error(message);
}

// The refusal for one thing already where the copy must write.
std::string alreadyThere(const fs::path &place)
{
    return "Could not copy the new library onto the stick: " + pathToUtf8(place)
           + " is already there, and Seabass does not write over it. It may be left from an earlier try: "
             "remove it, or pick a stick without it, then try again.";
}

// What is found where the copy wants to put something. Looking never
// throws: a place that cannot be looked at gets its own words.
fs::file_type foundAt(const fs::path &place, bool followLinks)
{
    std::error_code error;
    const fs::file_status found = followLinks ? fs::status(place, error) : fs::symlink_status(place, error);
    if (found.type() == fs::file_type::none || found.type() == fs::file_type::unknown) {
        const std::string next = error == std::errc::permission_denied
                                     ? ". Seabass is not allowed to look there. Check that the stick can be read, "
                                       "then try again."
                                     : ". The stick may have been unplugged. Plug it in again, then try again.";
        throw std::runtime_error("Could not copy the new library onto the stick: " + pathToUtf8(place)
                                 + " could not be looked at" + (error ? " (" + error.message() + ")" : std::string())
                                 + next);
    }
    return found.type();
}

// The copy is all or nothing. Before the first byte goes over, every
// place it will write to is looked at, and anything already there
// refuses the whole copy: Seabass writes over nothing on the stick.
// After that, whatever stops it (a failed write, a failed flush, Cancel),
// each file and each folder this run made is removed again, and only
// those, so the stick is as it was and nothing is in the way of a retry.
// A folder is only removed while it is empty.
// Every folder and file it makes goes into `record` as it is made, and
// stays there whether it is taken back or not (#232): a pull can make a
// removal look done when it was not.
void copyLibraryDatabaseLast(const fs::path &scratch, const fs::path &destination,
                             application::ProgressReporter &reporter, const application::CancellationToken &cancel,
                             std::vector<MadeOnTarget> &record)
{
    std::vector<fs::path> folders;
    std::vector<fs::path> files;
    std::vector<fs::path> databases;
    std::uintmax_t total = 0;
    try {
        for (auto it = fs::recursive_directory_iterator(scratch); it != fs::recursive_directory_iterator(); ++it) {
            const fs::path relative = fs::relative(it->path(), scratch);
            if (it->is_directory()) {
                folders.push_back(relative);
                continue;
            }
            const fs::path extension = it->path().extension();
            (extension == ".db" || extension == ".db-journal" || extension == ".db-wal" ? databases : files)
                .push_back(relative);
            total += it->file_size();
        }
    } catch (const fs::filesystem_error &e) {
        throw std::runtime_error("Could not copy the new library onto the stick: its own copy in "
                                 + pathToUtf8(scratch) + " could not be read (" + e.code().message()
                                 + "). Nothing was written to the stick. Try again.");
    }
    // The same order every time, whatever order the folder is read in. A
    // folder sorts before what is in it.
    std::sort(folders.begin(), folders.end());
    std::sort(files.begin(), files.end());
    std::sort(databases.begin(), databases.end());
    files.insert(files.end(), databases.begin(), databases.end());

    // Nothing is made or written until all of it has been looked at.
    std::vector<fs::path> inTheWay;
    std::vector<fs::path> foldersToMake;  // above and including the target, deepest first
    for (fs::path place = destination; !place.empty(); place = place.parent_path()) {
        const fs::file_type found = foundAt(place, true);
        if (found != fs::file_type::not_found) {
            if (found != fs::file_type::directory) {
                inTheWay.push_back(place);
            }
            break;
        }
        foldersToMake.push_back(place);
        if (place == place.parent_path()) {
            break;
        }
    }
    for (const fs::path &relative : folders) {
        const fs::file_type found = foundAt(destination / relative, false);
        if (found != fs::file_type::not_found && found != fs::file_type::directory) {
            inTheWay.push_back(destination / relative);
        }
    }
    for (const fs::path &relative : files) {
        if (foundAt(destination / relative, false) != fs::file_type::not_found) {
            inTheWay.push_back(destination / relative);
        }
    }
    if (inTheWay.size() == 1) {
        throw std::runtime_error(alreadyThere(inTheWay.front()));
    }
    if (!inTheWay.empty()) {
        std::string names;
        for (const fs::path &place : inTheWay) {
            names += (names.empty() ? "" : ", ") + pathToUtf8(place);
        }
        throw std::runtime_error(
            "Could not copy the new library onto the stick: these are already there, and Seabass does not write "
            "over them: " + names + ". They may be left from an earlier try: remove them, or pick a stick without "
            "them, then try again.");
    }

    reporter.start("Copying to stick", total);
    const auto began = std::chrono::steady_clock::now();
    const std::string target = pathToUtf8(destination);
    std::uintmax_t copied = 0;
    std::uintmax_t flushedAt = 0;
    std::uintmax_t ticked = 0;
    // A flush that fails stops the copy there and then: the system
    // reports a lost write once, so a later flush may say all is well,
    // and nothing more is sent after a write is known to be lost. Where
    // no flush is offered (Windows) neither is an error.
    const auto flush = [&] {
        flushedAt = copied;
        std::error_code error;
        const FilesystemFlush flushed = flushFilesystemOfChecked(target, error);
        if (flushed == FilesystemFlush::Failed) {
            throw std::runtime_error(
                "Could not copy the new library onto the stick: making sure it had reached the stick failed"
                + (error ? " (" + error.message() + ")" : std::string())
                + ". The stick may have been unplugged. Plug it in again, then try again.");
        }
        if (flushed == FilesystemFlush::Done) {
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
            if (seconds > 0.0 && copied > 0) {
                reporter.throughput(static_cast<double>(copied) / seconds);
            }
        }
    };
    std::vector<fs::path> madeFolders;
    std::vector<fs::path> made;
    // Removes what this run made, and answers the files and folders that
    // would not go. The streams are closed by then: they live inside the loop.
    const auto takeBack = [&]() -> std::string {
        std::string left;
        for (const fs::path &file : made) {
            std::error_code failed;
            fs::remove(file, failed);
            if (failed) {
                left += (left.empty() ? "" : ", ") + pathToUtf8(file);
            }
            if (const std::string written = pathToUtf8(file); isEngineDbPath(written)) {
                try {
                    noteAnalysisFileWritten(written);
                } catch (...) {
                }
            }
        }
        for (auto folder = madeFolders.rbegin(); folder != madeFolders.rend(); ++folder) {
            std::error_code failed;
            fs::remove(*folder, failed);  // not recursive: only while it is empty
            if (failed) {
                left += (left.empty() ? "" : ", ") + pathToUtf8(*folder);
            }
        }
        return left;
    };
    const auto makeFolder = [&](const fs::path &folder) {
        std::error_code error;
        if (fs::create_directory(folder, error)) {
            madeFolders.push_back(folder);
            record.push_back({pathToUtf8(folder), true, 0, {}, {}});
        } else if (error) {
            throwFolderFailed(folder, error);
        }
    };
    std::vector<std::string> databasesWritten;
    std::vector<char> chunk(CopyChunk);
    // The file being written, by its place in `record`; its time window
    // closes when it is closed, or when the copy stops.
    std::optional<std::size_t> writing;
    const auto doneWriting = [&] {
        if (writing) {
            record[*writing].doneAt = fs::file_time_type::clock::now();
            writing.reset();
        }
    };
    try {
        for (auto folder = foldersToMake.rbegin(); folder != foldersToMake.rend(); ++folder) {
            makeFolder(*folder);
        }
        for (const fs::path &relative : folders) {
            makeFolder(destination / relative);
        }
        for (const fs::path &relative : files) {
            const fs::path to = destination / relative;
            // Once more, right before it is opened: nothing that was
            // there gets into `made`.
            if (foundAt(to, false) != fs::file_type::not_found) {
                throw std::runtime_error(alreadyThere(to));
            }
            errno = 0;
            std::ifstream in(scratch / relative, std::ios::binary);
            if (!in) {
                const int error = errno;
                throw std::runtime_error("Could not copy the new library onto the stick: its own copy "
                                         + pathToUtf8(scratch / relative) + " could not be opened"
                                         + systemSaid(error) + ". Try again.");
            }
            errno = 0;
            const fs::file_time_type openedAt = fs::file_time_type::clock::now();
            std::ofstream out(to, std::ios::binary);
            if (!out) {
                throwCopyFailed(to, errno);
            }
            made.push_back(to);
            record.push_back({pathToUtf8(to), false, 0, openedAt, openedAt});
            writing = record.size() - 1;
            // Counted against the size of the copy in scratch: a read that
            // stops early looks like the end of the file to the stream,
            // and part of a database would go onto the stick for the
            // whole (#296).
            std::error_code sizeError;
            const std::uintmax_t size = fs::file_size(scratch / relative, sizeError);
            if (sizeError) {
                throw std::runtime_error("Could not copy the new library onto the stick: the size of its own copy "
                                         + pathToUtf8(scratch / relative) + " is not known (" + sizeError.message()
                                         + "). Try again.");
            }
            const auto &stopsAt = readStopsAtForTesting();
            const std::optional<std::size_t> stop =
                stopsAt ? stopsAt(pathToUtf8(scratch / relative)) : std::optional<std::size_t>();
            std::uintmax_t fileCopied = 0;
            for (;;) {
                if (cancel.cancelled()) {
                    throw application::OperationCancelled();
                }
                errno = 0;
                in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                if (in.bad()) {
                    const int error = errno;
                    throw std::runtime_error("Could not copy the new library onto the stick: reading its own copy "
                                             + pathToUtf8(scratch / relative) + " failed" + systemSaid(error)
                                             + ". Try again.");
                }
                std::streamsize got = in.gcount();
                if (stop && fileCopied + static_cast<std::uintmax_t>(got) > *stop) {
                    got = static_cast<std::streamsize>(*stop > fileCopied ? *stop - fileCopied : 0);
                }
                if (got <= 0) {
                    break;
                }
                errno = 0;
                if (!out.write(chunk.data(), got)) {
                    throwCopyFailed(to, errno);
                }
                fileCopied += static_cast<std::uintmax_t>(got);
                record[*writing].bytesSent = fileCopied;
                copied += static_cast<std::uintmax_t>(got);
                if (copied - flushedAt >= CopyFlushWindow) {
                    errno = 0;
                    if (!out.flush()) {
                        throwCopyFailed(to, errno);
                    }
                    flush();
                }
                // Its count only once the last flush is done.
                if (const std::uintmax_t at = std::min(copied, total - 1); at > ticked) {
                    ticked = at;
                    reporter.tick(at);
                }
            }
            if (fileCopied != size) {
                throw std::runtime_error("Could not copy the new library onto the stick: only "
                                         + std::to_string(fileCopied) + " of the " + std::to_string(size)
                                         + " bytes of its own copy " + pathToUtf8(scratch / relative)
                                         + " could be read. Try again.");
            }
            errno = 0;
            out.close();
            doneWriting();
            if (!out) {
                throwCopyFailed(to, errno);
            }
            if (std::string written = pathToUtf8(to); isEngineDbPath(written)) {
                databasesWritten.push_back(std::move(written));
            }
        }
        // The last moment a Cancel can still stop it.
        if (cancel.cancelled()) {
            throw application::OperationCancelled();
        }
        flush();
    } catch (const application::OperationCancelled &) {
        doneWriting();
        const std::string left = takeBack();
        if (left.empty()) {
            throw;
        }
        throw std::runtime_error("The copy onto the stick was stopped, but these parts of the new library could not "
                                 "be removed again: " + left + ". Remove them before you create the library again.");
    } catch (const std::exception &e) {
        doneWriting();
        const std::string left = takeBack();
        if (left.empty()) {
            throw;
        }
        throw std::runtime_error(std::string(e.what()) + " These parts of the new library could not be removed "
                                 "again: " + left + ". Remove them before you try again.");
    } catch (...) {
        doneWriting();
        takeBack();
        throw;
    }
    for (const std::string &written : databasesWritten) {
        noteAnalysisFileWritten(written);
    }
    reporter.tick(total);
}

}  // namespace

using infrastructure::ScratchDirGuard;

namespace
{
// The parenthetical reason a playlist was not created, shared by
// describePlaylistNotCreated and the track lines that name the same
// playlist (#336).
std::string notCreatedReason(PlaylistNotCreatedWhy why)
{
    switch (why) {
    case PlaylistNotCreatedWhy::ParentNotInSource:
        return "its folder is not in the source";
    case PlaylistNotCreatedWhy::InParentCycle:
        return "the source lists it inside itself";
    case PlaylistNotCreatedWhy::FolderNotCreated:
        return "its folder could not be created";
    case PlaylistNotCreatedWhy::NotInSourceTree:
        return "it is not in the source's playlist list";
    case PlaylistNotCreatedWhy::NoFoldersInThisEngine:
        return "this Engine library version has no folders";
    case PlaylistNotCreatedWhy::CreateFailed:
        return "Engine did not accept it";
    }
    return "";
}
}  // namespace

std::string describePlaylistNotCreated(const PlaylistNotCreated &entry)
{
    return entry.path + " (" + notCreatedReason(entry.why) + ")";
}

std::string describeCoversNotReadWhole(const std::vector<std::string> &covers)
{
    if (covers.empty()) {
        return {};
    }
    constexpr std::size_t kNamed = 5;
    const bool one = covers.size() == 1;
    std::string text = one ? std::string("One cover image could not be read whole and was left out: ")
                           : std::to_string(covers.size()) + " cover images could not be read whole and were left out: ";
    const std::size_t named = std::min(covers.size(), kNamed);
    for (std::size_t i = 0; i < named; ++i) {
        if (i > 0) {
            text += ", ";
        }
        text += covers[i];
    }
    if (covers.size() > named) {
        text += " and " + std::to_string(covers.size() - named) + " more";
    }
    text += one ? ". The disk it is on may be failing: check that disk, then create the library again to include it."
                : ". The disk they are on may be failing: check that disk, then create the library again to include them.";
    return text;
}

std::string describeCuesLeftWithoutRate(const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return {};
    }
    constexpr std::size_t kNamed = 5;
    const bool one = titles.size() == 1;
    std::string text = one ? std::string("One track is in the new library without its cue points: ")
                           : std::to_string(titles.size()) + " tracks are in the new library without their cue points: ";
    for (std::size_t i = 0; i < std::min(titles.size(), kNamed); ++i) {
        text += (i > 0 ? ", \"" : "\"") + titles[i] + "\"";
    }
    if (titles.size() > kNamed) {
        text += " and " + std::to_string(titles.size() - kNamed) + " more";
    }
    return text + (one ? ". Its audio file" : ". Their audio files")
        + " could not be read, so Seabass cannot tell where the cue points belong in Engine. rekordbox still has them: "
          "check that the "
        + (one ? "file is on the stick, load the track" : "files are on the stick, load the tracks")
        + " once on a player, then run Sync to copy them.";
}

std::string describePlaylistEntryNotAdded(const PlaylistEntryNotAdded &entry)
{
    if (entry.playlistNotCreated) {
        // The playlist itself was not created (named in playlistsNotCreated
        // too): its tracks are in the library, but there was no playlist to
        // add them to. Named here with their playlist, not dropped without
        // a word (#336).
        std::string named;
        for (std::size_t i = 0; i < entry.failedExamples.size(); ++i) {
            named += (i == 0 ? "" : ", ") + entry.failedExamples[i];
        }
        const int more = entry.failedTracks - static_cast<int>(entry.failedExamples.size());
        if (more > 0) {
            named += " and " + std::to_string(more) + " more";
        }
        const bool one = entry.failedTracks == 1;
        return (one ? std::string("One track (") : std::to_string(entry.failedTracks) + " tracks (") + named
               + ") could not be added to " + entry.playlistPath + ", because that playlist could not be created ("
               + notCreatedReason(entry.notCreatedWhy) + "). " + (one ? "It is" : "They are")
               + " in the library itself";
    }
    if (entry.failedTracks > 0) {
        std::string named;
        for (std::size_t i = 0; i < entry.failedExamples.size(); ++i) {
            named += (i == 0 ? "" : ", ") + entry.failedExamples[i];
        }
        const int more = entry.failedTracks - static_cast<int>(entry.failedExamples.size());
        if (more > 0) {
            named += " and " + std::to_string(more) + " more";
        }
        const bool one = entry.failedTracks == 1;
        return (one ? std::string("One track (") : std::to_string(entry.failedTracks) + " tracks (") + named
               + ") could not be added to " + entry.playlistPath
               + (entry.failedReason.empty()
                  ? std::string()
                  : std::string(one ? ", because the library said: " : ", the first because the library said: ")
                        + entry.failedReason)
               + ". " + (one ? "It is" : "They are") + " in the library, so you can add "
               + (one ? "it" : "them") + " to the playlist by hand";
    }
    const std::string track = entry.artist.empty() ? entry.trackTitle : entry.trackTitle + " by " + entry.artist;
    const std::string times = entry.extraCopies <= 1 ? std::string("twice") : std::to_string(entry.extraCopies + 1) + " times";
    return track + " is in " + entry.playlistPath + " " + times
           + ". Engine keeps one entry, so you can remove the extra ones in rekordbox if you like";
}

std::string describePlaylistRenamed(const PlaylistRenamed &entry)
{
    const std::string kind = entry.folder ? "folder" : "playlist";
    if (entry.unnamed) {
        return "A " + kind + " without a name"
               + (entry.folderPath.empty() ? std::string() : " in " + entry.folderPath) + " is now called "
               + entry.newName + ", because Engine needs a name";
    }
    std::string because;
    if (entry.semicolon) {
        because = "Engine does not take a \";\" in a name";
    }
    if (entry.sameNameInFolder) {
        // Engine keeps folders as playlists, and one name per folder for
        // both: "another playlist" covers a folder of that name too.
        because += std::string(because.empty() ? "" : " and ")
                   + std::string(entry.folderPath.empty() ? "another playlist at the top level has the same name"
                                                          : "another playlist in that folder has the same name");
    }
    return entry.path + " was renamed to " + entry.newName + ", because " + because;
}

EngineLibraryCreationResult EngineLibraryCreator::create(const std::string &directory,
                                                           const std::vector<domain::Track> &tracks,
                                                           EngineSchemaGeneration schemaGeneration,
                                                           const std::vector<domain::PlaylistInfo> &playlistTree,
                                                           application::ProgressReporter &reporter,
                                                           const application::CancellationToken &cancel,
                                                           std::optional<std::uint64_t> rekordboxLibrarySequence,
                                                           const SampleRateSource &sampleRateSource,
                                                           const ScratchLibraryStep &beforeCopy)
{
    EngineLibraryCreationResult result;
    result.tracksTotal = static_cast<int>(tracks.size());

    bool exists = false;
    try {
        exists = djinterop::engine::database_exists(directory);
    } catch (const std::exception &e) {
        // A throw here means an m.db was found and could not be read (a
        // damaged file, a newer Engine version, or the stick not answering):
        // a missing library is a plain "false".
        result.errorMessage = "There is an Engine Library at " + directory + " that Seabass could not read ("
                              + e.what()
                              + "). Nothing was changed there. If the stick was only just plugged in, plug it in "
                                "again and try again. Otherwise move that Engine Library folder away, then try again.";
        return result;
    }
    if (exists) {
        result.errorMessage = "An Engine Library already exists at " + directory + ": refusing to overwrite it.";
        return result;
    }

    // Every track insert is its own implicit SQLite transaction (libdjinterop
    // exposes no public transaction control), which means its own fsync.
    // On fast local storage that's cheap enough to hide; on the slow
    // removable media this library is actually destined for, thousands of
    // individual fsyncs is what makes a large library take a very long
    // time. Rather than patching the vendored library to add transaction
    // batching, the whole database is instead built in a scratch directory
    // on local storage (temp_directory_path() -- /tmp is tmpfs on most
    // Linux setups, and even when it isn't, it's still far faster than a
    // USB stick or SD card), then copied onto the real target in one pass
    // at the end -- a handful of large sequential writes instead of one
    // fsync per track. As a side effect, this also means a crash or a
    // yanked cable during the (now fast) build phase leaves the real stick
    // completely untouched, instead of the half-written "Engine Library"
    // folder this feature used to leave behind before this change.
    fs::path scratchDir;
    try {
        scratchDir = makeOwnFolder(fs::temp_directory_path(), "seabass-engine-build-");
    } catch (const std::exception &e) {
        result.errorMessage = e.what();
        return result;
    }
    ScratchDirGuard scratchGuard{scratchDir};

    // Each created track's path in the new library, against the image the
    // rekordbox side already resolved for it. Outlives the block below,
    // because the art is written once that database connection is closed.
    std::map<std::string, std::string> artworkByTrackPath;
    // Every row made, for beforeCopy.
    std::vector<CreatedRow> createdRows;

    try {
        {
            auto db = djinterop::engine::create_database(pathToUtf8(scratchDir), schemaFor(schemaGeneration));

            reporter.start("Creating Engine Library", tracks.size());
            size_t processed = 0;
            // Filled as tracks are created, spent once they all exist.
            PlaylistMembers playlistMembers;
            UnplacedPlaylists unplacedPlaylists;
            std::set<std::uint32_t> treeIds;
            for (const domain::PlaylistInfo &node : playlistTree) {
                treeIds.insert(node.id);
            }

            for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
                const domain::Track &track = tracks[trackIndex];
                if (cancel.cancelled()) {
                    // The scratch copy dies with scratchGuard; the stick
                    // has not been touched yet.
                    result.cancelled = true;
                    reporter.finish();
                    return result;
                }
                // Streaming tracks have no local file by design (see
                // Track::streamingSource's own doc comment) and rows with no
                // resolved file path can't be referenced from a fresh
                // library at all -- both are skipped, not fabricated.
                if (!track.streamingSource.empty() || track.filePath.empty()) {
                    result.tracksSkipped++;
                    reporter.tick(++processed);
                    continue;
                }

                djinterop::track_snapshot snapshot;
                snapshot.title = track.title.empty() ? std::nullopt : std::optional(track.title);
                snapshot.artist = track.artist.empty() ? std::nullopt : std::optional(track.artist);
                if (track.bpm > 0.0) {
                    snapshot.bpm = track.bpm;
                }
                if (auto key = parseRekordboxKey(track.key)) {
                    snapshot.key = *key;
                }
                if (track.durationSeconds > 0.0) {
                    snapshot.duration =
                        std::chrono::milliseconds(static_cast<int64_t>(track.durationSeconds * 1000.0));
                }
                if (track.bitrate > 0) {
                    snapshot.bitrate = track.bitrate;
                }
                if (track.rating.has_value()) {
                    // Track::rating is 0-5 stars; Engine's own scale is 0-100.
                    snapshot.rating = *track.rating * 20;
                }
                if (!track.comment.empty()) {
                    snapshot.comment = track.comment;
                }
                if (track.fileSizeBytes > 0) {
                    snapshot.file_bytes = track.fileSizeBytes;
                }

                // Relative to the library, in the generic spelling; the
                // file's own path when the two share no root (another
                // Windows drive). See engineRelativePath for both cases.
                snapshot.relative_path = engineRelativePath(track.filePath, directory);

                // An MP3 with cues has its start read once: its frame
                // header gives the rate, with the correction on or off,
                // and its lead-in the shift, only with it on. A track
                // without cues is not asked at all: opening its file would
                // buy a stand-in grid at the right rate that a 2.x or 3.x
                // library drops again (markTracksForDeviceAnalysis), at the
                // price of a TagLib read of every file on the stick over
                // USB. Its grid stays at 44.1 kHz, self-consistent, as it
                // always was.
                const bool hasGrid = track.bpm > 0.0 && track.durationSeconds > 0.0;
                const bool cuedMp3 = !track.cues.empty() && domain::hasMp3Extension(track.filePath);
                const std::optional<domain::Mp3LeadIn> leadIn =
                    cuedMp3 ? audio::readMp3LeadIn(track.filePath) : std::nullopt;
                const std::optional<double> cueRate = !track.cues.empty()
                    ? resolveSampleRate(track.filePath, leadIn, sampleRateSource)
                    : std::nullopt;
                const double sampleRate = cueRate.value_or(DefaultSampleRate);

                // Simple, approximate two-point beatgrid: assumes the track
                // starts exactly on a downbeat at sample 0, then a second
                // marker far enough out to cover the whole track at a
                // constant BPM. Not a substitute for a real per-beat grid --
                // see this class's own doc comment for why that's out of
                // scope for now -- but gives Engine something to quantize/
                // sync against rather than nothing at all. Not at a guessed
                // rate where there are cues to place: it would become the
                // row's own.
                if (hasGrid && (cueRate || track.cues.empty())) {
                    double secondsPerBeat = 60.0 / track.bpm;
                    double totalBeats = track.durationSeconds / secondsPerBeat;
                    int64_t sampleCount = static_cast<int64_t>(track.durationSeconds * sampleRate);
                    std::vector<djinterop::beatgrid_marker> grid = {
                        {0, 0.0},
                        {static_cast<int>(totalBeats), totalBeats * secondsPerBeat * sampleRate},
                    };
                    snapshot.beatgrid = djinterop::engine::normalize_beatgrid(grid, sampleCount);
                    snapshot.sample_rate = sampleRate;
                    snapshot.sample_count = static_cast<unsigned long long>(sampleCount);
                }

                // The lead-in shift read from the file this row will name,
                // the same bytes the Engine reader reads it from later.
                const double shiftMs = !track.cues.empty() && shiftsCueTimeline(track.filePath, track.streamingSource)
                    ? engineCueShiftMs(leadIn)
                    : 0.0;
                if (cueRate) {
                    result.cuesCopied += applyCuesToSnapshot(snapshot, track.cues, shiftMs, *cueRate, result);
                } else if (!track.cues.empty()) {
                    result.cuesLeftWithoutRate.push_back(
                        track.title.empty() ? pathToUtf8(pathFromUtf8(track.filePath).filename()) : track.title);
                }

                djinterop::track created = db.create_track(snapshot);
                result.tracksCreated++;
                if (track.namesUnread) {
                    result.tracksWithNamesUnread++;
                }
                if (track.artworkUnread) {
                    result.tracksWithArtworkUnread++;
                }
                if (track.cuesDamaged) {
                    result.tracksWithCuesUnread++;
                }
                if (track.commentUnread) {
                    result.tracksWithCommentUnread++;
                }
                createdRows.push_back({trackIndex, created.id()});
                if (!track.artworkPath.empty()) {
                    std::error_code artEc;
                    if (fs::exists(pathFromUtf8(track.artworkPath), artEc)) {
                        artworkByTrackPath[snapshot.relative_path.value_or("")] = track.artworkPath;
                    }
                }
                const std::string memberTitle = !track.title.empty()
                    ? track.title
                    : pathToUtf8(pathFromUtf8(track.filePath).filename());
                for (const domain::PlaylistMembership &membership : track.playlists) {
                    if (membership.playlistId != 0 && treeIds.count(membership.playlistId) != 0) {
                        playlistMembers[membership.playlistId].push_back(
                            {membership.position, created, memberTitle, track.artist});
                    } else {
                        // Not placeable, and not silent: named in the result,
                        // keyed by the membership's own id so two unknown
                        // playlists do not collapse into one (#326).
                        unplacedPlaylists.insert({membership.playlistId, membership.name});
                    }
                }
                reporter.tick(++processed);
            }
            reporter.finish();

            result.playlistsCreated = createPlaylists(db, playlistTree, playlistMembers, unplacedPlaylists, reporter, cancel, result);
            // Cancelling during the playlist pass is still cancelling.
            // createPlaylists() stops on the flag and returns what it
            // managed, but nothing here looked -- so the library went on
            // to be copied to the stick and reported as created, with
            // however many playlists happened to exist when the user
            // pressed the button. The track loop above returns
            // result.cancelled for exactly this reason and the stick is
            // untouched at that point; this is the same moment, one pass
            // later, and the scratch copy dies with scratchGuard the
            // same way.
            if (cancel.cancelled()) {
                result.cancelled = true;
                reporter.finish();
                return result;
            }
            // db goes out of scope here, closing its SQLite connection (and
            // with it, any pending journal) before the raw files underneath
            // are copied below -- copying while the connection is still open
            // would risk copying an inconsistent file.
        }

        // Still on the scratch copy, with the connection closed: the one
        // check that decides whether real hardware will accept this
        // library at all. A failure here stops before the copy, so the
        // destination keeps whatever it had (nothing) rather than
        // receiving a library the player would refuse.
        if (std::string informationRow = verifyInformationRowAtIdOne(scratchDir); !informationRow.empty()) {
            result.errorMessage = informationRow;
            return result;
        }

        // Also on the scratch copy: this library is an import of that
        // export, so it says so (see the header). Not a condition of the
        // library working -- a schema without the column simply has no
        // prompt to suppress -- so a failure is reported as a flag.
        if (rekordboxLibrarySequence) {
            result.rekordboxImportRecorded = markRekordboxLibraryImported(
                std::string(), *rekordboxLibrarySequence, nullptr, {}, pathToUtf8(engineDatabaseFile(scratchDir)));
        }

        // Cover art, also on the scratch copy. Unlike the row above this
        // is not a condition of the library working: a failure here costs
        // the covers, so it is reported as a count rather than an error.
        const int artworkGiven = copyArtworkInto(scratchDir, artworkByTrackPath, result.coversNotReadWhole);
        result.artworkCopied = artworkGiven < 0 ? 0 : artworkGiven;

        // Also on the scratch copy, and also not a condition of the
        // library working: without this the player believes every track
        // has already been analysed and draws an empty waveform.
        const int marked = markTracksForDeviceAnalysis(scratchDir);
        result.tracksLeftForDeviceAnalysis = marked < 0 ? 0 : marked;

        // Still on the scratch copy, on rows as the player expects to
        // analyse them: the caller's own work (rekordbox's analysis), which
        // goes onto the stick with the rest or not at all.
        if (beforeCopy) {
            beforeCopy(pathToUtf8(scratchDir), createdRows);
            if (cancel.cancelled()) {
                result.cancelled = true;
                reporter.finish();
                return result;
            }
        }

        // One pass of large sequential writes onto the real target, instead
        // of the many small fsync'd writes the per-track loop above would
        // otherwise have done directly against it.
        result.copyBegan = true;
        copyLibraryDatabaseLast(scratchDir, pathFromUtf8(directory), reporter, cancel, result.madeOnTarget);
        reporter.finish();
    } catch (const application::OperationCancelled &) {
        // From beforeCopy, or from the copy itself, which has taken back
        // what it made: the stick is as it was, and the scratch copy dies
        // with scratchGuard.
        result.cancelled = true;
        reporter.finish();
    } catch (const std::exception &e) {
        result.errorMessage = e.what();
    }

    return result;
}

}  // namespace seabass::infrastructure::engine

namespace seabass::infrastructure::engine
{

namespace
{
// A FAT stick keeps a file's time to two seconds.
constexpr auto MadeOnTargetSlack = std::chrono::seconds(2);

std::string madeOnTargetRefused(const std::string &why)
{
    return "Seabass removed nothing: " + why
           + ". Something else may have written to the stick since the copy stopped. Look at the stick, remove "
             "what is not wanted yourself, then create the library again.";
}

// A place that cannot be looked at says nothing about what is there: the
// stick may have gone again, or be failing.
std::string madeOnTargetUnreadable(const std::string &why)
{
    return "Seabass removed nothing: " + why
           + ". Put the USB Stick in again, then Carry On. If this comes back, check the stick.";
}
}  // namespace

MadeOnTargetFound findMadeOnTarget(const std::vector<MadeOnTarget> &made)
{
    MadeOnTargetFound found;
    std::vector<fs::path> listed;
    listed.reserve(made.size());
    for (const MadeOnTarget &entry : made) {
        listed.push_back(pathFromUtf8(entry.path).lexically_normal());
    }
    const auto isListed = [&](const fs::path &place) {
        const fs::path normal = place.lexically_normal();
        return std::find(listed.begin(), listed.end(), normal) != listed.end();
    };
    const auto refuse = [&](const std::string &why) {
        found.present.clear();
        found.refusal = madeOnTargetRefused(why);
        return found;
    };
    const auto unreadable = [&](const std::string &why) {
        found.present.clear();
        found.refusal = madeOnTargetUnreadable(why);
        return found;
    };
    std::vector<std::string> files;
    std::vector<std::string> folders;
    for (const MadeOnTarget &entry : made) {
        const fs::path place = pathFromUtf8(entry.path);
        std::error_code error;
        const fs::file_status status = fs::symlink_status(place, error);
        if (status.type() == fs::file_type::not_found) {
            continue;  // taken back, or it never reached the stick
        }
        if (error || status.type() == fs::file_type::none || status.type() == fs::file_type::unknown) {
            return unreadable(entry.path + " could not be looked at" + (error ? " (" + error.message() + ")" : ""));
        }
        if (entry.folder) {
            if (status.type() != fs::file_type::directory) {
                return refuse(entry.path + " is no longer the folder the copy made");
            }
            fs::directory_iterator it(place, error);
            for (; !error && it != fs::directory_iterator(); it.increment(error)) {
                if (!isListed(it->path())) {
                    return refuse(pathToUtf8(it->path()) + " is there now, and the copy did not put it there");
                }
            }
            if (error) {
                return unreadable("what is in " + entry.path + " could not be read (" + error.message() + ")");
            }
            folders.push_back(entry.path);
            continue;
        }
        if (status.type() != fs::file_type::regular) {
            return refuse(entry.path + " is no longer the file the copy made");
        }
        const std::uintmax_t size = fs::file_size(place, error);
        if (error) {
            return unreadable("the size of " + entry.path + " is not known (" + error.message() + ")");
        }
        if (size > entry.bytesSent) {
            return refuse(entry.path + " is bigger than the copy made it");
        }
        const fs::file_time_type changed = fs::last_write_time(place, error);
        if (error) {
            return unreadable("the time of " + entry.path + " is not known (" + error.message() + ")");
        }
        if (changed < entry.openedAt - MadeOnTargetSlack || changed > entry.doneAt + MadeOnTargetSlack) {
            return refuse(entry.path + " was changed after the copy stopped");
        }
        files.push_back(entry.path);
    }
    // Files first, then folders, deepest first: the copy made a folder
    // before what is in it.
    found.present = std::move(files);
    found.present.insert(found.present.end(), folders.rbegin(), folders.rend());
    return found;
}

std::string removeMadeOnTarget(const std::vector<MadeOnTarget> &made, const std::vector<std::string> &shown)
{
    const MadeOnTargetFound found = findMadeOnTarget(made);
    if (!found.refusal.empty()) {
        return found.refusal;
    }
    // A folder has no time to check, so one that came back since the list
    // was shown would pass findMadeOnTarget: only what was shown goes.
    for (const std::string &place : found.present) {
        if (std::find(shown.begin(), shown.end(), place) == shown.end()) {
            return madeOnTargetRefused(place + " is there now, and was not in the list you said OK to");
        }
    }
    std::string left;
    for (const std::string &place : found.present) {
        std::error_code error;
        fs::remove(pathFromUtf8(place), error);  // a folder only while it is empty
        if (error) {
            left += (left.empty() ? "" : ", ") + place + " (" + error.message() + ")";
        }
    }
    if (left.empty()) {
        return {};
    }
    return "Seabass could not remove all of what the stopped copy left on the stick: " + left
           + ". Check that the stick is in and can be written to, then try again.";
}

}  // namespace seabass::infrastructure::engine
