// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>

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
};
std::string renamedHereKey(std::uint32_t id);
// The id of a note's key; nullopt for any other key.
std::optional<std::uint32_t> renamedHereId(const std::string &key);
// The note about `id`; nullopt without one, or one this build cannot read.
std::optional<RenamedHere> renamedHere(const RekordboxBaseline &record, std::uint32_t id);

// After a save of Seabass's own that moved `id` from `was` to `is` in
// export.pdb: noted, unless a note has an older place, and no longer noted
// where that older place is `is`.
void noteRenamedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t pdbSequence, const PlaylistPlace &was,
                     const PlaylistPlace &is);
// The save left export.pdb at `after`: the notes written at `before` go along.
void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after);

// Whether rekordbox (`tree`, its export in the record's shape) has `id` just
// where the note says, and the record has it somewhere else.
bool keepsNameOfBefore(const RekordboxBaseline &tree, const RekordboxBaseline &record, std::uint32_t id);

// Puts every playlist and folder of `rekordbox` that keepsNameOfBefore to
// where the record has it, with all that is in it, except `notThese`. A
// folder Seabass made, which the export does not have, comes along where one
// was moved into it, and one rekordbox has no more where the DJ answered to
// keep the playlist there (declined under its key). Gives the ids it moved. One that cannot be placed (its
// new folder is gone, or is another by now) stays as rekordbox has it.
std::set<std::uint32_t> nameAsHere(RekordboxBaseline &rekordbox, const RekordboxBaseline &record,
                                   const std::set<std::uint32_t> &notThese = {});

// The notes of a Sync's record `next`, made of `rekordbox` (its export, as
// exported): previous's, as long as rekordbox has the old name and `next`
// the new one. With one name in both the note has done its work, unless
// export.pdb is still as Seabass left it. Gone too where rekordbox has a
// third name. The answer to keep the new name goes along with its note.
void carryRenameNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox);

}  // namespace seabass::domain
