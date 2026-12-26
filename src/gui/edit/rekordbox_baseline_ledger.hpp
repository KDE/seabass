// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <functional>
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
// (application::normalizedPathKey). The `pathKeyOf` of the same, for a
// stick nobody asked about two files under one key; what has the stick's
// own keys (application::StickTrackKeys, #474) hands them in instead.
std::string baselinePathKey(const std::string &stickRelativePath);
using BaselineKeyFunction = std::function<std::string(const std::string &stickRelativePath)>;

// The writes keyed for the baseline; a write whose file is not under the
// stick root has no key and is left out.
std::vector<domain::SeabassWrite> seabassWritesFor(const std::string &stickRoot,
                                                   const std::vector<RekordboxWrite> &writes,
                                                   const BaselineKeyFunction &pathKeyOf = baselinePathKey);

// What runSaveLoop() reads before anything is written: whether the stick
// has a baseline, its header's pdb sequence, and export.pdb's.
struct BaselineAtSaveStart
{
    // A save with a rekordbox path and a baseline on the stick.
    bool exists = false;
    std::string file;  // UTF-8
    // The record's companion (rekordbox_baseline_more_file.hpp), UTF-8,
    // when it is there; whether or not the record is. Backed up with it.
    std::string moreFile;
    std::optional<std::uint64_t> baselineSequence;
    std::optional<std::uint64_t> pdbSequence;
    std::string error;  // the header could not be read
    // The record has every change Seabass made so far
    // (rekordboxBaselineInStep): a save that keeps it so says so in the log.
    // Also asked of a save without a rekordbox path, which changes nothing
    // the record holds.
    bool inStep = false;
    // And had them before the last save too (RecordInStepBefore).
    bool inStepBefore = false;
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
    // Engine's playlists at that time, read with `side`: path to id.
    std::map<std::string, std::int64_t> enginePlaylists;
};
BaselineAtSaveStart readBaselineAtSaveStart(const SaveContext &ctx);
// Fills `start.side`. For a save that may write export.pdb on a stick with
// a record: it reads the whole of export.pdb.
void readRekordboxBeforeSave(const SaveContext &ctx, BaselineAtSaveStart &start);

// The record after a save that does not make it itself. First, item by
// item, what rekordbox and Engine both have now, whoever changed it and in
// however many saves (domain::adoptAgreed, #457): after every save, one that
// wrote to Engine alone included. Then the save's rekordbox writes as
// Seabass's own (domain::recordSeabassWrites).
//
// The record's pdb sequence says which export has been dealt with. It
// follows export.pdb where the record was current at save start (its
// sequence equal to export.pdb's then), whatever moved it (#404). Not
// current means rekordbox exported in between: then it moves on only once
// Sync would have nothing to write or to ask in the library (#451). What
// Sync refuses, and cues, grids and waveforms, do not hold the sequence
// back; the record keeps its own value of them, so they are still offered.
//
// A save with no rekordbox path leaves the record alone, but where it wrote
// a genre (into Engine, then) and the stick has a record, the record's
// companion is written again, bound to the record as it stands, with the
// genres every library agrees on after the save (#368 S3); a failure there
// is a warning and leaves the record not in step.

// Whether the save wrote something onto rekordbox that the record must
// follow: a cue, rating or comment write, or a genre it changed
// (AfterCommit::genres.changed). The agreed genres alone are not: a Sync
// lists every track whose genres agree, and the record would move on
// every save.
bool rekordboxWrittenBy(const SaveContext::AfterCommit &after);

QString recordOriginLedger(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                           const std::string &label);
// What Undo Last Save put back is in step when the record says so, and either
// the save it took back found it so (`before`, from that save's line in the
// log) or the record is at export.pdb's sequence.
void noteRecordAfterUndo(SaveContext &ctx, bool before);
// The last line of a save in the stick's log (RecordInStepLogLine), once its
// record and everything else is written: when the save left the record in
// step, or failed and went back to where it was. After Undo Last Save always
// one line, the other one if the record is not in step. `nothingRun`: the
// save was cancelled before its first change, and counts as one that went
// back (#504).
void logRecordInStep(SaveContext &ctx, const BaselineAtSaveStart &start, bool wentBack, bool nothingRun = false);

// The remembered answers of `baseline` that stay in a record made from
// `rekordbox` although their item was not offered: the analysis answers
// (#136), and a rating kept as Engine's or the mark of a comment Seabass
// wrote (#108) while rekordbox still holds the value they stand for.
void carryRememberedAnswers(const std::string &stickRoot, const std::vector<domain::Track> &rekordbox,
                            const domain::RekordboxBaseline *baseline, const std::set<std::string> &applied,
                            std::map<std::string, std::string> &declined,
                            const BaselineKeyFunction &pathKeyOf = baselinePathKey);

// "Seabass <version>", the baseline header's writer.
std::string baselineWriter();

}  // namespace seabass::gui
