// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <vector>

#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"

// The rekordbox baseline (domain/rekordbox_baseline.hpp) as the saves keep
// it: the two path functions every writer of it shares, and the origin
// ledger of a save that does not record the baseline itself
// (docs/sync-after-rekordbox-export-plan.md, "When the baseline is
// written", case 2).
namespace seabass::gui
{

// Track::filePath (absolute, on today's mount point) to the path from the
// stick root, '/'-separated; empty when the file is not under the root.
// Lexical only, so it answers for a stick that is gone too. The
// `stickRelativeOf` of baselineFrom, nextBaseline and the planner: the
// page has to pass these two, or its keys and the save's differ. It is
// application::stickRelativePathOf, so the two cannot drift.
std::string baselineStickRelativePath(const std::string &stickRoot, const std::string &filePath);
// The stick-relative path to the baseline's pathKey
// (application::normalizedPathKey). The `pathKeyOf` of the same.
std::string baselinePathKey(const std::string &stickRelativePath);

// The writes keyed for the baseline; a write whose file is not under the
// stick root has no key and is left out.
std::vector<domain::SeabassWrite> seabassWritesFor(const std::string &stickRoot,
                                                   const std::vector<RekordboxWrite> &writes);

// What runSaveLoop() reads before anything is written: whether the stick
// has a baseline, its header's pdb sequence, and export.pdb's.
struct BaselineAtSaveStart
{
    // A save with a rekordbox path and a baseline on the stick.
    bool exists = false;
    std::string file;  // UTF-8
    std::optional<std::uint64_t> baselineSequence;
    std::optional<std::uint64_t> pdbSequence;
    std::string error;  // the header could not be read
    // The record has every change Seabass made so far
    // (rekordboxBaselineInStep): a save that keeps it so says so in the log.
    // Also asked of a save without a rekordbox path, which changes nothing
    // the record holds.
    bool inStep = false;
    // Whether the record is there could not be told (why): never taken
    // for no record, and never written over.
    std::string notLookedAt;
    // export.pdb's tracks and playlists before the save wrote anything
    // (readRekordboxBeforeSave), in the record's shape and without cues:
    // what differs from it after the save is the save's own (#457). Unset
    // with a reason in sideError when it could not be read; unset without
    // one when the save has nothing to write there.
    std::optional<domain::RekordboxBaseline> side;
    std::string sideError;
};
BaselineAtSaveStart readBaselineAtSaveStart(const SaveContext &ctx);
// Fills `start.side`. For a save that may write export.pdb on a stick with
// a record: it reads the whole of export.pdb.
void readRekordboxBeforeSave(const SaveContext &ctx, BaselineAtSaveStart &start);

// The origin ledger of a save that does not record the baseline itself:
// merges the save's rekordbox writes into the baseline as Seabass's own
// (domain::recordSeabassWrites), and advances its pdb sequence to
// export.pdb's after the save only when the baseline was current at save
// start (its sequence equal to export.pdb's then). It advances on any save
// that moved the sequence, with or without such writes: a playlist, folder,
// import or grid copy save moves it too (#404). Not current means rekordbox
// exported in between, and advancing would hide that export's changes;
// then only the ledger is merged, unless Engine turns out level with all of
// rekordbox's library after the save: then the record moves on whole, but
// for the cue, grid and waveform items and the refusals, which are asked
// again (#451).
//
// The playlists, folders, members, order and tracks the save changed are
// taken into the record item by item (domain::adoptSaveChanges, #457). When
// either side of the comparison could not be read, the record stays as it
// is, its sequence too, and the log says why: a record behind asks again,
// a wrong one would undo what somebody did.
//
// A record not in step (an older Seabass saved and left its own changes out)
// stays that way, and the plan asks instead of guessing, until a save finds
// nothing left to ask: then it is levelled as above and in step from then on.
//
// Nothing when the stick had no baseline, or the save wrote nothing on the
// rekordbox side and left export.pdb's sequence where it was (a failed
// save among them). Written atomically, `label`'s record backing the file up
// first if the upfront pass did not. Returns a warning, empty when it
// recorded or had nothing to record.
QString recordOriginLedger(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                           const std::string &label);
// What Undo Last Save put back is in step when the record says so, and either
// the save it took back found it so (`before`, from that save's line in the
// log) or the record is at export.pdb's sequence.
void noteRecordAfterUndo(SaveContext &ctx, bool before);
// The last line of a save in the stick's log (RecordInStepLogLine), once its
// record and everything else is written: when the save left the record in
// step, or failed and went back to where it was. After Undo Last Save always
// one line, the other one if the record is not in step.
void logRecordInStep(SaveContext &ctx, const BaselineAtSaveStart &start, bool wentBack);

// The remembered answers of `baseline` that stay in a record made from
// `rekordbox` although their item was not offered: the analysis answers
// (#136), and a rating kept as Engine's or the mark of a comment Seabass
// wrote (#108) while rekordbox still holds the value they stand for.
void carryRememberedAnswers(const std::string &stickRoot, const std::vector<domain::Track> &rekordbox,
                            const domain::RekordboxBaseline *baseline, const std::set<std::string> &applied,
                            std::map<std::string, std::string> &declined);

// "Seabass <version>", the baseline header's writer.
std::string baselineWriter();

}  // namespace seabass::gui
