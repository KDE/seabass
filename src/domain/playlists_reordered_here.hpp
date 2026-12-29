// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "domain/rekordbox_baseline.hpp"

namespace seabass::domain
{

// The order of a playlist's tracks that Seabass changed (#571). rekordbox's
// own collection keeps the earlier one, so its next export brings that back,
// which is no change made in rekordbox. The record has the order both
// libraries were given, and this note under the id the one rekordbox had, so
// a third order is a change. A declined entry outside the itemKey grammar, as
// the other seabass: marks are:
//
//   seabass:order:<id>    "<export number> <pathKey>\n<pathKey>\n..."
//
// The number is export.pdb's as Seabass last left it: at that number the new
// order there is Seabass's own writing, and no word from rekordbox. A Seabass
// without this (1.0.7 and older) reads the line as any other declined entry
// and never takes it for a decline; its Sync drops it. Seabass 2.0 has the
// same line.
struct ReorderedHere
{
    std::uint64_t pdbSequence = 0;
    std::vector<std::string> was;
};
std::string reorderedHereKey(std::uint32_t id);
std::optional<std::uint32_t> reorderedHereId(const std::string &key);
std::optional<ReorderedHere> reorderedHere(const RekordboxBaseline &record, std::uint32_t id);
void writeReorderedHere(RekordboxBaseline &record, std::uint32_t id, const ReorderedHere &note);
// The state the question about it is answered for: the earlier order, so a
// track added in rekordbox does not ask again.
std::string reorderedHereState(const ReorderedHere &note);

// Whether the tracks two lists share, each where it is first, are in one
// order.
bool sameOrder(const std::vector<std::string> &a, const std::vector<std::string> &b);

// After a save: export.pdb had `id`'s tracks as `before` and has them as
// `after`; the record had `recorded` and has what it took. The save's own
// change is noted, with the order `before` unless that is still Seabass's
// and an older one is noted. An order taken that the save did not make is
// rekordbox's: nothing left to note.
void noteReorderedHere(RekordboxBaseline &record, std::uint32_t id, std::uint64_t pdbSequence,
                       const std::vector<std::string> &before, const std::vector<std::string> &after,
                       const std::vector<std::string> &recorded);
// The save left export.pdb at `after`: the notes written at `before` go along.
void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after);

// The notes of a Sync's record `next`, made of `rekordbox` (its export, as
// exported): previous's, as long as rekordbox has the earlier order and
// `next` the new one. With one order in both the note has done its work,
// unless export.pdb is still as Seabass left it. Gone too where rekordbox has
// a third.
void carryOrderNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox);

}  // namespace seabass::domain
