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

// The order of a playlist's tracks that Seabass changed (#571). rekordbox's
// own collection keeps the earlier one, so its next export brings that back,
// which is no change made in rekordbox. The record has the order both
// libraries were given, and this note under the id the one rekordbox had, so
// another is told from it. A declined entry outside the itemKey grammar, as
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
// The save left export.pdb at `after`: the notes written at `before` go along.
void followOwnSave(RekordboxBaseline &record, std::uint64_t before, std::uint64_t after);

// The notes of a Sync's record `next`, made of `rekordbox` (its export, as
// exported): previous's, until an answer, in `applied`, gives Engine
// rekordbox's order, or the record has the noted one. Not where both have one
// order: that may be Seabass's own, under a number a player raised. A third
// order that the record did not take is noted in place of the earlier one, so
// it is asked about and never ticked. A track put in since is noted where
// rekordbox has it, so that a move of it is seen too. An answer to keep
// Engine's order goes along.
void carryOrderNotes(RekordboxBaseline &next, const RekordboxBaseline *previous, const RekordboxBaseline &rekordbox,
                     const std::set<std::string> &applied);

}  // namespace seabass::domain
