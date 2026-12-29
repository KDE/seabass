// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/rekordbox_baseline.hpp"

namespace seabass::domain
{

// A node's own title: its path below its parent's.
std::string titleOf(const RekordboxBaseline &tree, const BaselinePlaylist &playlist);

// Where a playlist or folder is, by itself: what is in it follows.
struct PlaylistPlace
{
    std::uint32_t parentId = 0;
    std::string title;

    bool operator==(const PlaylistPlace &) const = default;
};
PlaylistPlace placeOf(const RekordboxBaseline &tree, const BaselinePlaylist &playlist);

// A playlist or folder Seabass renamed or moved (#562). rekordbox's own
// collection keeps the old name, so its next export brings that back, which
// says nothing about rekordbox. The record has the name both libraries were
// given, and this note under the id says where rekordbox had it before the
// first rename. A declined entry outside the itemKey grammar, as the other
// seabass: marks are:
//
//   seabass:renamed:<id>    "<export number> <parent id> <title>"
//
// The number is export.pdb's as Seabass last left it: at that number the new
// name there is Seabass's own writing, and no word from rekordbox. A Seabass
// without this (1.0.7 and older) reads the line as any other declined entry
// and never takes it for a decline; its Sync drops it, and then the rename
// comes back as it used to.
struct RenamedHere
{
    std::uint64_t pdbSequence = 0;
    PlaylistPlace was;
    // rekordbox may have the new name by now: export.pdb had it under a number
    // that is not Seabass's, after a player's visit or an export of a rename
    // made there too. Any other name is then asked about. In the line, a "?"
    // behind the parent id.
    bool unsure = false;
};
std::string renamedHereKey(std::uint32_t id);
// The id of a note's key; nullopt for any other key.
std::optional<std::uint32_t> renamedHereId(const std::string &key);
// The note about `id`; nullopt without one, or one this build cannot read.
std::optional<RenamedHere> renamedHere(const RekordboxBaseline &record, std::uint32_t id);

// After a save of Seabass's own that moved `id` from `was` to `is` in
// export.pdb: noted, unless a note has an older place, and no longer noted
// where that older place is `is`. Where rekordbox may have `was` too by now,
// the note is unsure, or has that one. The save took export.pdb from
// `sequenceBefore` to `sequenceAfter`.
void noteRenamedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t sequenceBefore,
                     std::uint64_t sequenceAfter, const PlaylistPlace &was, const PlaylistPlace &is);
// The save left export.pdb at `after`: the notes written at `before` go
// along, those of an order below too.
void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after);

// Whether rekordbox (`tree`, its export in the record's shape) has `id` just
// where the note says, and the record has it somewhere else.
bool keepsNameOfBefore(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id);

// Whether the note is unsure, and rekordbox has `id` elsewhere than the record.
bool nameUnsure(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id);
// And no answer to keep the record's holds: that is one given to the noted name.
bool asksAboutName(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id);

// Puts every playlist and folder of `rekordbox` that keepsNameOfBefore, or
// whose name is unsure, to where the record has it, with all that is in it,
// except `notThese`. A folder Seabass made, which the export does not have,
// comes along where one was moved into it, and one rekordbox has no more where
// the DJ answered to keep the playlist there (declined under its key). Gives
// the ids it moved. One that cannot be placed (its new folder is gone, or is
// another by now) stays as rekordbox has it.
std::set<std::uint32_t> nameAsHere(RekordboxBaseline &rekordbox, const RekordboxBaseline &record,
                                   const std::set<std::uint32_t> &notThese = {});

// The notes of a Sync's record `next`, made of `rekordbox` (its export, as
// exported): previous's, as long as rekordbox has the old name and `next`
// the new one. With one name in both it is unsure from then on, unless
// export.pdb is still as Seabass left it. Gone where rekordbox has a third
// name; an unsure note takes that one instead, if the record did not. The
// answer to keep the new name goes along with its note.
void carryRenameNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox);

// The same for the order of a playlist's tracks (#571): Seabass changed it,
// and rekordbox's next export has the earlier one again, which is no change
// made in rekordbox. The note has that earlier order, so another one is
// told from it. As a line:
//
//   seabass:order:<id>    "<export number> <pathKey>\n<pathKey>\n..."
//
// Older builds do with it what they do with a rename's.
struct ReorderedHere
{
    std::uint64_t pdbSequence = 0;
    std::vector<std::string> was;
};
std::string reorderedHereKey(std::uint32_t id);
std::optional<std::uint32_t> reorderedHereId(const std::string &key);
std::optional<ReorderedHere> reorderedHere(const RekordboxBaseline &record, std::uint32_t id);
void writeReorderedHere(RekordboxBaseline &record, std::uint32_t id, const ReorderedHere &note);
// The state the question about it is answered for: rekordbox's order, of
// orderAskedAbout, so a track added in rekordbox does not ask again.
std::string reorderedHereState(const ReorderedHere &note);

// Whether the tracks two lists share, each where it is first, are in one
// order.
bool sameOrder(const std::vector<std::string> &a, const std::vector<std::string> &b);

// Whether rekordbox's list has the noted order still, going by the tracks the
// record has: another is one put in.
bool hasOrderOfBefore(const ReorderedHere &note, const std::vector<std::string> &rekordbox,
                      const std::vector<std::string> &recorded);

// The order a Sync asks about where rekordbox's is not the record's: the
// noted one, or the one rekordbox has by now, of the tracks the record has.
ReorderedHere orderAskedAbout(const ReorderedHere &note, const std::vector<std::string> &rekordbox,
                              const std::vector<std::string> &recorded);

// After a save that took export.pdb from `sequenceBefore` to `sequenceAfter`,
// and `id`'s tracks there from `before` to `after`; the record had `recorded`
// and has what it took. The save's own change is noted, taken or not, with
// the order `before` unless that is still Seabass's and an older one is
// noted. Put back to the noted one while rekordbox may have `before` too, that
// is noted. An order taken that no save made is rekordbox's: nothing left to
// note.
void noteReorderedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t sequenceBefore,
                       std::uint64_t sequenceAfter, const std::vector<std::string> &before,
                       const std::vector<std::string> &after, const std::vector<std::string> &recorded);
// As carryRenameNotes, but the note goes only with an answer, in `applied`,
// that gives Engine rekordbox's order, or where the record has the noted one:
// the same order in both may be Seabass's own, under a number a player raised.
// A third order that the record did not take is noted in place of the earlier
// one, so it is asked about and never ticked. A track put in since is noted
// where rekordbox has it, so that a move of it is seen too. An answer to keep
// Engine's order goes along.
void carryOrderNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox,
                     const std::set<std::string> &applied);

// Whether a declined entry's key is one of these notes.
bool isNoteOfBefore(const std::string &key);

}  // namespace seabass::domain
