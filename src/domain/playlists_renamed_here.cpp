// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlists_renamed_here.hpp"

#include <algorithm>
#include <charconv>
#include <functional>
#include <iterator>
#include <map>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace seabass::domain
{

namespace
{

template<typename Number>
std::optional<Number> numberIn(std::string_view text)
{
    Number value{};
    const auto *end = text.data() + text.size();
    // charconv-ok: ids and export numbers, unsigned integers (no_float_charconv_test cannot see a template's type)
    const auto result = std::from_chars(text.data(), end, value);
    return text.empty() || result.ec != std::errc() || result.ptr != end ? std::nullopt : std::optional<Number>(value);
}

std::string renamedHead()
{
    return seabassMarkKey("renamed:");
}

std::vector<std::uint32_t> notedIds(const RekordboxBaseline &record)
{
    std::vector<std::uint32_t> ids;
    const std::string head = renamedHead();
    for (auto it = record.declined.lower_bound(head); it != record.declined.end() && it->first.starts_with(head); ++it) {
        if (const auto id = renamedHereId(it->first)) {
            ids.push_back(*id);
        }
    }
    return ids;
}

void writeNote(RekordboxBaseline &record, std::uint32_t id, const RenamedHere &note)
{
    record.declined[renamedHereKey(id)] =
        std::to_string(note.pdbSequence) + " " + std::to_string(note.was.parentId) + " " + note.was.title;
}

}  // namespace

// Not cut at the last "/", since a title may hold one (#327).
std::string titleOf(const RekordboxBaseline &tree, const BaselinePlaylist &playlist)
{
    const BaselinePlaylist *parent = playlist.parentId ? tree.findPlaylist(playlist.parentId) : nullptr;
    if (!parent || playlist.path.rfind(parent->path + "/", 0) != 0) {  // path-ok: below its own parent, by id
        return playlist.path;
    }
    return playlist.path.substr(parent->path.size() + 1);
}

PlaylistPlace placeOf(const RekordboxBaseline &tree, const BaselinePlaylist &playlist)
{
    return {playlist.parentId, titleOf(tree, playlist)};
}

std::string renamedHereKey(std::uint32_t id)
{
    return renamedHead() + std::to_string(id);
}

std::optional<std::uint32_t> renamedHereId(const std::string &key)
{
    const std::string head = renamedHead();
    return key.starts_with(head) ? numberIn<std::uint32_t>(std::string_view(key).substr(head.size())) : std::nullopt;
}

std::optional<RenamedHere> renamedHere(const RekordboxBaseline &record, std::uint32_t id)
{
    const auto it = record.declined.find(renamedHereKey(id));
    if (it == record.declined.end()) {
        return std::nullopt;
    }
    const std::string_view text = it->second;
    const std::size_t first = text.find(' ');
    const std::size_t second = first == std::string_view::npos ? first : text.find(' ', first + 1);
    if (second == std::string_view::npos || second + 1 == text.size()) {
        return std::nullopt;
    }
    const auto sequence = numberIn<std::uint64_t>(text.substr(0, first));
    const auto parentId = numberIn<std::uint32_t>(text.substr(first + 1, second - first - 1));
    if (!sequence || !parentId) {
        return std::nullopt;
    }
    return RenamedHere{*sequence, {*parentId, std::string(text.substr(second + 1))}};
}

void noteRenamedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t pdbSequence, const PlaylistPlace &was,
                     const PlaylistPlace &is)
{
    const auto noted = renamedHere(record, id);
    if ((noted ? noted->was : was) == is) {
        record.declined.erase(renamedHereKey(id));
        return;
    }
    writeNote(record, id, {pdbSequence, noted ? noted->was : was});
}

void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after)
{
    for (const std::uint32_t id : notedIds(record)) {
        if (auto note = renamedHere(record, id); note && note->pdbSequence == before) {
            note->pdbSequence = after;
            writeNote(record, id, *note);
        }
    }
}

bool keepsNameOfBefore(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id)
{
    const auto note = renamedHere(record, id);
    const BaselinePlaylist *theirs = tree.findPlaylist(id);
    const BaselinePlaylist *mine = record.findPlaylist(id);
    return note && theirs && mine && theirs->folder == mine->folder && placeOf(tree, *theirs) == note->was
        && placeOf(record, *mine) != note->was;
}

std::set<std::uint32_t> nameAsHere(RekordboxBaseline &rekordbox, const RekordboxBaseline &record,
                                   const std::set<std::uint32_t> &notThese)
{
    std::set<std::uint32_t> placed;
    for (const std::uint32_t id : notedIds(record)) {
        if (!notThese.contains(id) && keepsNameOfBefore(rekordbox, record, id)) {
            placed.insert(id);
        }
    }
    if (placed.empty()) {
        return placed;
    }

    std::unordered_map<std::uint32_t, const BaselinePlaylist *> theirs;
    for (const auto &playlist : rekordbox.playlists) {
        theirs.emplace(playlist.id, &playlist);
    }
    const auto placeNow = [&](std::uint32_t id) -> std::optional<PlaylistPlace> {
        const auto at = theirs.find(id);
        if (at == theirs.end() || placed.contains(id)) {
            const BaselinePlaylist *mine = record.findPlaylist(id);
            return mine ? std::optional<PlaylistPlace>(placeOf(record, *mine)) : std::nullopt;
        }
        return placeOf(rekordbox, *at->second);
    };
    // Whether a folder above a moved one is one to be in: rekordbox's, or
    // one Seabass made that the export does not have. rekordbox may have
    // given that one's id to another. Or one rekordbox has no more, with the
    // answer to keep the playlist in it.
    const auto isTheFolder = [&](std::uint32_t id, bool keptThere) {
        const BaselinePlaylist *mine = record.findPlaylist(id);
        const bool madeHere = mine && mine->folder && itemOrigin(record, playlistItemKey(id)) == ItemOrigin::Seabass;
        const auto at = theirs.find(id);
        if (at == theirs.end()) {
            return madeHere || (keptThere && mine && mine->folder);
        }
        return at->second->folder && (!madeHere || placed.contains(id) || placeNow(id) == placeOf(record, *mine));
    };
    // One without its place, or going round in itself, stays where rekordbox
    // has it; another may then have no place either.
    for (bool again = true; again;) {
        again = false;
        for (const std::uint32_t id : std::set<std::uint32_t>(placed)) {
            const bool keptThere = record.declined.contains(playlistItemKey(id));
            std::set<std::uint32_t> seen{id};
            for (std::uint32_t at = placeNow(id)->parentId; at != 0;) {
                const auto place = isTheFolder(at, keptThere) ? placeNow(at) : std::nullopt;
                if (!place || !seen.insert(at).second) {
                    placed.erase(id);
                    again = true;
                    break;
                }
                at = place->parentId;
            }
        }
    }
    if (placed.empty()) {
        return placed;
    }

    std::vector<BaselinePlaylist> broughtAlong;
    std::set<std::uint32_t> brought;
    for (const std::uint32_t id : placed) {
        for (std::uint32_t at = placeNow(id)->parentId; at != 0; at = placeNow(at)->parentId) {
            if (!theirs.contains(at) && brought.insert(at).second) {
                broughtAlong.push_back(*record.findPlaylist(at));
            }
        }
    }
    std::map<std::uint32_t, std::string> paths;
    const std::function<std::string(std::uint32_t, std::size_t)> pathOf = [&](std::uint32_t id, std::size_t depth) {
        if (const auto known = paths.find(id); known != paths.end()) {
            return known->second;
        }
        const auto at = theirs.find(id);
        const BaselinePlaylist *own = at == theirs.end() ? record.findPlaylist(id) : at->second;
        const auto place = placeNow(id);
        std::string path = own ? own->path : std::string();
        const bool byItself = placed.contains(id) || !theirs.contains(id);
        // Not where rekordbox's own paths do not nest.
        const bool nests = place && (byItself || place->parentId == 0 || place->title != path);
        if (nests && depth <= rekordbox.playlists.size() + broughtAlong.size()) {
            path = place->parentId == 0 ? place->title : pathOf(place->parentId, depth + 1) + "/" + place->title;
        }
        paths[id] = path;
        return path;
    };
    std::map<std::uint32_t, std::uint32_t> parents;
    for (const std::uint32_t id : placed) {
        parents[id] = placeNow(id)->parentId;
    }
    for (const auto &playlist : rekordbox.playlists) {
        pathOf(playlist.id, 0);
    }
    for (auto &folder : broughtAlong) {
        folder.path = pathOf(folder.id, 0);
    }
    for (auto &playlist : rekordbox.playlists) {
        playlist.path = paths.at(playlist.id);
        if (const auto parent = parents.find(playlist.id); parent != parents.end()) {
            playlist.parentId = parent->second;
        }
    }
    rekordbox.playlists.insert(rekordbox.playlists.end(), std::make_move_iterator(broughtAlong.begin()),
                               std::make_move_iterator(broughtAlong.end()));
    return placed;
}

void carryRenameNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox)
{
    std::erase_if(next.declined, [](const auto &entry) { return renamedHereId(entry.first).has_value(); });
    if (!previous) {
        return;
    }
    for (const std::uint32_t id : notedIds(*previous)) {
        const auto note = renamedHere(*previous, id);
        const BaselinePlaylist *recorded = next.findPlaylist(id);
        const BaselinePlaylist *before = previous->findPlaylist(id);
        if (!note || !recorded || !before || placeOf(next, *recorded) == note->was) {
            continue;
        }
        if (const BaselinePlaylist *theirs = rekordbox.findPlaylist(id)) {
            const PlaylistPlace place = placeOf(rekordbox, *theirs);
            const bool asLeftHere = place == placeOf(*previous, *before)
                && (rekordbox.pdbSequence == previous->pdbSequence || rekordbox.pdbSequence == note->pdbSequence);
            if (place != note->was && !asLeftHere) {
                continue;
            }
        }
        writeNote(next, id, *note);
        if (const auto kept = previous->declined.find(playlistItemKey(id)); kept != previous->declined.end()) {
            next.declined.insert(*kept);
        }
    }
}

}  // namespace seabass::domain
