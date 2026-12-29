// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlists_reordered_here.hpp"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <set>
#include <string_view>
#include <system_error>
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

std::string reorderedHead()
{
    return seabassMarkKey("order:");
}

std::optional<std::uint32_t> idAfter(const std::string &head, const std::string &key)
{
    return key.starts_with(head) ? numberIn<std::uint32_t>(std::string_view(key).substr(head.size())) : std::nullopt;
}

// The ids of the notes under `head`.
std::vector<std::uint32_t> notedIds(const RekordboxBaseline &record, const std::string &head)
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

void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after)
{
    for (const std::uint32_t id : notedIds(record, reorderedHead())) {
        const std::string key = reorderedHereKey(id);
        if (const auto text = noteText(record, key); text && text->pdbSequence == before) {
            std::string now = std::to_string(after) + " " + std::string(text->was);
            record.declined[key] = std::move(now);
        }
    }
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

}  // namespace seabass::domain
