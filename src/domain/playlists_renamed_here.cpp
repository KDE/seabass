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
#include <unordered_set>
#include <utility>
#include <vector>

#include "domain/engine_update_planning.hpp"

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

std::string reorderedHead()
{
    return seabassMarkKey("order:");
}

std::optional<std::uint32_t> idAfter(const std::string &head, const std::string &key)
{
    return key.starts_with(head) ? numberIn<std::uint32_t>(std::string_view(key).substr(head.size())) : std::nullopt;
}

// The ids of the notes under `head`.
std::vector<std::uint32_t> notedIds(const RekordboxBaseline &record, const std::string &head = renamedHead())
{
    std::vector<std::uint32_t> ids;
    for (auto it = record.declined.lower_bound(head); it != record.declined.end() && it->first.starts_with(head); ++it) {
        if (const auto id = idAfter(head, it->first)) {
            ids.push_back(*id);
        }
    }
    return ids;
}

// A note's text: the export number, and what rekordbox had.
struct NoteText
{
    std::uint64_t pdbSequence = 0;
    std::string_view was;
};

std::optional<NoteText> noteText(const RekordboxBaseline &record, const std::string &key)
{
    const auto it = record.declined.find(key);
    if (it == record.declined.end()) {
        return std::nullopt;
    }
    const std::string_view text = it->second;
    const std::size_t space = text.find(' ');
    const auto sequence = numberIn<std::uint64_t>(text.substr(0, space));
    if (!sequence || space == std::string_view::npos || space + 1 == text.size()) {
        return std::nullopt;
    }
    return NoteText{*sequence, text.substr(space + 1)};
}

// Whether the record's own value in `rekordbox`, its export, is only what
// Seabass wrote there.
bool stillAsLeftHere(std::uint64_t noted, const RekordboxBaseline &previous, const RekordboxBaseline &rekordbox)
{
    return rekordbox.pdbSequence == previous.pdbSequence || rekordbox.pdbSequence == noted;
}

void writeNote(RekordboxBaseline &record, std::uint32_t id, const RenamedHere &note)
{
    record.declined[renamedHereKey(id)] = std::to_string(note.pdbSequence) + " " + std::to_string(note.was.parentId)
        + (note.unsure ? "? " : " ") + note.was.title;
}

// Those of `list` that `in` has.
std::vector<std::string> onlyIn(const std::vector<std::string> &list, const std::vector<std::string> &in)
{
    const std::unordered_set<std::string_view> has(in.begin(), in.end());
    std::vector<std::string> out;
    std::copy_if(list.begin(), list.end(), std::back_inserter(out),
                 [&](const std::string &key) { return has.contains(key); });
    return out;
}

// The note also has the tracks put in since, each where rekordbox has it, so
// that a move of one is seen; and none that is gone from the record.
void learnAdded(ReorderedHere &note, const std::vector<std::string> &rekordbox, const std::vector<std::string> &recorded)
{
    note.was = onlyIn(note.was, recorded);
    std::unordered_set<std::string> noted(note.was.begin(), note.was.end());
    auto at = note.was.begin();  // after the one before it in rekordbox
    for (const std::string &key : onlyIn(rekordbox, recorded)) {
        if (noted.insert(key).second) {
            at = std::next(note.was.insert(at, key));
        } else if (const auto there = std::find(at, note.was.end(), key); there != note.was.end()) {
            at = std::next(there);
        }
    }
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
    return idAfter(renamedHead(), key);
}

std::optional<RenamedHere> renamedHere(const RekordboxBaseline &record, std::uint32_t id)
{
    const auto text = noteText(record, renamedHereKey(id));
    const std::size_t space = text ? text->was.find(' ') : std::string_view::npos;
    if (space == std::string_view::npos || space + 1 == text->was.size()) {
        return std::nullopt;
    }
    std::string_view parent = text->was.substr(0, space);
    const bool unsure = parent.ends_with('?');
    parent.remove_suffix(unsure ? 1 : 0);
    const auto parentId = numberIn<std::uint32_t>(parent);
    if (!parentId) {
        return std::nullopt;
    }
    return RenamedHere{text->pdbSequence, {*parentId, std::string(text->was.substr(space + 1))}, unsure};
}

void noteRenamedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t sequenceBefore,
                     std::uint64_t sequenceAfter, const PlaylistPlace &was, const PlaylistPlace &is)
{
    const auto noted = renamedHere(record, id);
    // Whether rekordbox may have `was` too by now, and not only the noted one.
    const bool unsure = noted && was != noted->was && (noted->unsure || noted->pdbSequence != sequenceBefore);
    const PlaylistPlace earlier = noted && !(unsure && noted->was == is) ? noted->was : was;
    if (earlier == is) {
        record.declined.erase(renamedHereKey(id));
        return;
    }
    writeNote(record, id, {sequenceAfter, earlier, unsure && earlier == noted->was});
}

void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after)
{
    for (const std::string &head : {renamedHead(), reorderedHead()}) {
        for (const std::uint32_t id : notedIds(record, head)) {
            const std::string key = head + std::to_string(id);
            if (const auto text = noteText(record, key); text && text->pdbSequence == before) {
                std::string now = std::to_string(after) + " " + std::string(text->was);
                record.declined[key] = std::move(now);
            }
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

bool nameUnsure(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id)
{
    const auto note = renamedHere(record, id);
    const BaselinePlaylist *theirs = tree.findPlaylist(id);
    const BaselinePlaylist *mine = record.findPlaylist(id);
    return note && note->unsure && theirs && mine && theirs->folder == mine->folder
        && placeOf(tree, *theirs) != placeOf(record, *mine);
}

bool asksAboutName(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id)
{
    return nameUnsure(tree, record, id)
        && (!record.declined.contains(playlistItemKey(id)) || !keepsNameOfBefore(tree, record, id));
}

std::set<std::uint32_t> nameAsHere(RekordboxBaseline &rekordbox, const RekordboxBaseline &record,
                                   const std::set<std::uint32_t> &notThese)
{
    std::set<std::uint32_t> placed;
    for (const std::uint32_t id : notedIds(record)) {
        if (!notThese.contains(id) && (keepsNameOfBefore(rekordbox, record, id) || nameUnsure(rekordbox, record, id))) {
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
        auto note = renamedHere(*previous, id);
        const BaselinePlaylist *recorded = next.findPlaylist(id);
        const BaselinePlaylist *before = previous->findPlaylist(id);
        if (!note || !recorded || !before || placeOf(next, *recorded) == note->was) {
            continue;
        }
        if (const BaselinePlaylist *theirs = rekordbox.findPlaylist(id)) {
            const PlaylistPlace place = placeOf(rekordbox, *theirs);
            if (place == placeOf(*previous, *before)) {
                // One name in both: Seabass's own writing, or by a higher
                // number maybe a rename made in rekordbox too.
                note->unsure = note->unsure || !stillAsLeftHere(note->pdbSequence, *previous, rekordbox);
            } else if (place != note->was) {
                if (!note->unsure || placeOf(next, *recorded) == place) {
                    continue;
                }
                // A third name that the record did not take: noted once it is
                // answered, as until then it may be another playlist's. An
                // answer about the one before does not go for it.
                const std::string key = playlistItemKey(id);
                const auto earlier = previous->declined.find(key);
                if (const auto now = next.declined.find(key); now != next.declined.end()) {
                    if (earlier != previous->declined.end() && now->second == earlier->second) {
                        next.declined.erase(now);
                    } else {
                        note->was = place;
                    }
                }
                writeNote(next, id, *note);
                continue;
            }
        }
        writeNote(next, id, *note);
        if (const auto kept = previous->declined.find(playlistItemKey(id)); kept != previous->declined.end()) {
            next.declined.insert(*kept);
        }
    }
}

std::string reorderedHereKey(std::uint32_t id)
{
    return reorderedHead() + std::to_string(id);
}

std::optional<std::uint32_t> reorderedHereId(const std::string &key)
{
    return idAfter(reorderedHead(), key);
}

std::optional<ReorderedHere> reorderedHere(const RekordboxBaseline &record, std::uint32_t id)
{
    const auto text = noteText(record, reorderedHereKey(id));
    if (!text) {
        return std::nullopt;
    }
    ReorderedHere note{text->pdbSequence, {}};
    for (std::string_view rest = text->was; !rest.empty();) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        if (end > 0) {
            note.was.emplace_back(rest.substr(0, end));
        }
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return note;
}

void writeReorderedHere(RekordboxBaseline &record, std::uint32_t id, const ReorderedHere &note)
{
    std::string text = std::to_string(note.pdbSequence);
    char between = ' ';
    for (const std::string &key : note.was) {
        text += between;
        text += key;
        between = '\n';
    }
    record.declined[reorderedHereKey(id)] = std::move(text);
}

std::string reorderedHereState(const ReorderedHere &note)
{
    std::string state = "order:";
    for (const std::string &key : note.was) {
        state += key + '\n';
    }
    return state;
}

bool sameOrder(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    const auto shared = [](const std::vector<std::string> &list, const std::vector<std::string> &other) {
        const std::unordered_set<std::string_view> in(other.begin(), other.end());
        std::unordered_set<std::string_view> seen;
        std::vector<std::string_view> out;
        for (const std::string &key : list) {
            if (in.contains(key) && seen.insert(key).second) {
                out.push_back(key);
            }
        }
        return out;
    };
    return shared(a, b) == shared(b, a);
}

bool hasOrderOfBefore(const ReorderedHere &note, const std::vector<std::string> &rekordbox,
                      const std::vector<std::string> &recorded)
{
    return sameOrder(onlyIn(rekordbox, recorded), note.was);
}

ReorderedHere orderAskedAbout(const ReorderedHere &note, const std::vector<std::string> &rekordbox,
                              const std::vector<std::string> &recorded)
{
    return hasOrderOfBefore(note, rekordbox, recorded)
        ? note
        : ReorderedHere{note.pdbSequence, onlyIn(firstOccurrences(rekordbox), recorded)};
}

void noteReorderedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t sequenceBefore,
                       std::uint64_t sequenceAfter, const std::vector<std::string> &before,
                       const std::vector<std::string> &after, const std::vector<std::string> &recorded)
{
    const std::string key = reorderedHereKey(id);
    const BaselinePlaylist *mine = record.findPlaylist(id);
    if (!mine || mine->folder) {
        record.declined.erase(key);
        return;
    }
    auto note = reorderedHere(record, id);
    // export.pdb is as Seabass left it: its order there is Seabass's own.
    const bool own = note && note->pdbSequence == sequenceBefore;
    if (sameOrder(before, after)) {
        if (note && !own && !sameOrder(mine->members, recorded) && sameOrder(mine->members, after)) {
            record.declined.erase(key);
        }
        return;
    }
    // Also where the record did not take the new order, as it does not of a
    // playlist with a track in it twice: the next Sync does.
    if (!note || (!own && !sameOrder(before, note->was) && !sameOrder(before, recorded))) {
        note = ReorderedHere{sequenceAfter, before};
    }
    if (sameOrder(note->was, after)) {
        if (own) {
            record.declined.erase(key);
            return;
        }
        note->was = before;  // rekordbox may have that one by now
    }
    note->pdbSequence = sequenceAfter;
    writeReorderedHere(record, id, *note);
}

void carryOrderNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox,
                     const std::set<std::string> &applied)
{
    std::erase_if(next.declined, [](const auto &entry) { return reorderedHereId(entry.first).has_value(); });
    if (!previous) {
        return;
    }
    for (const std::uint32_t id : notedIds(*previous, reorderedHead())) {
        auto note = reorderedHere(*previous, id);
        const BaselinePlaylist *recorded = next.findPlaylist(id);
        const BaselinePlaylist *before = previous->findPlaylist(id);
        if (!note || !recorded || recorded->folder || !before) {
            continue;
        }
        const BaselinePlaylist *theirs = rekordbox.findPlaylist(id);
        const bool earlier = theirs && hasOrderOfBefore(*note, theirs->members, before->members);
        // Seabass's own writing, by export.pdb's number; or the record's order,
        // and a player may have raised the number of what Seabass wrote.
        const bool nothingNew = theirs && !earlier
            && (rekordbox.pdbSequence == note->pdbSequence || sameOrder(theirs->members, before->members));
        if ((!theirs || earlier) && sameOrder(recorded->members, note->was)) {
            continue;
        }
        const bool third = theirs && !earlier && !nothingNew;
        if (third && sameOrder(recorded->members, theirs->members)) {
            if (applied.contains(orderItemKey(id))) {
                continue;  // the answer was rekordbox's order
            }
        } else if (third) {
            note = orderAskedAbout(*note, theirs->members, before->members);
        }
        const std::string answered = engineUpdateStateHash(reorderedHereState(*note));
        if (earlier || (third && !sameOrder(recorded->members, theirs->members))) {
            learnAdded(*note, theirs->members, recorded->members);
        }
        writeReorderedHere(next, id, *note);
        // An answer to keep Engine's order is about the order as noted now, and
        // an earlier one holds as long as the record keeps its own.
        const std::string key = orderItemKey(id);
        for (const auto *answers : {&std::as_const(next.declined), &previous->declined}) {
            if (const auto it = answers->find(key); it != answers->end()) {
                if (it->second == answered
                    && (answers == &next.declined || sameOrder(recorded->members, before->members))) {
                    next.declined[key] = engineUpdateStateHash(reorderedHereState(*note));
                }
                break;
            }
        }
    }
}

bool isNoteOfBefore(const std::string &key)
{
    return renamedHereId(key) || reorderedHereId(key);
}

}  // namespace seabass::domain
