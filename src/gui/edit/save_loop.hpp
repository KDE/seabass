// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>

#include <QLoggingCategory>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <vector>

#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/undo_tracking.hpp"

namespace seabass::gui
{

struct SaveLoopResult
{
    // Undo Last Save (or Carry On's put-back) refused because a record it
    // needs is gone or not the one its save made, the stick there; or
    // because the stick was not there to read them (SaveContext::undoRefusal).
    bool undoRecordsGone = false;
    bool undoStickGone = false;
    // The stick was too full for the undo's own note (#591).
    bool undoStickFull = false;
    // A library that was not part of that save uses a song the undo would
    // remove, or does not read (#640). The error says what to do.
    bool undoOtherLibrary = false;
    // Undo Last Save refused over work written on the stick since its save
    // (the offer goes). #413.
    bool undoNewerWork = false;
    // Refused before anything was written, for want of room on the stick:
    // the page says so with what can be done about it (#470).
    bool noRoom = false;
    // SaveContext::undoAsk(): the undo asks before it goes on over these
    // files (their keys); its error is the question.
    UndoAsked undoAsk;
    // A finished save: every file its records name (backed up, created,
    // moved), as the save left it (#413).
    gui::UndoFingerprints afterFingerprints;
    // Every file the records of this save name, finished or not: a save
    // that did not finish leaves them as nothing vouches for.
    std::vector<std::string> recordFiles;
    // SaveContext::putBackTimes(): a failed save's rollback.
    std::vector<SaveContext::PutBackTime> putBackTimes;
    // SaveContext::writtenTimes().
    std::map<std::string, std::filesystem::file_time_type> writtenTimes;
    // SaveContext::changedBeforeWriting().
    std::set<std::string> changedBeforeWriting;
    std::set<std::string> unknownBeforeWriting;
    // The files of each library another program wrote while this save
    // waited (#514), by path key: nothing of the save vouches for them.
    // And a file another put where a song of this save was to go (#583), or in
    // the place of one it was to write (#625).
    std::set<std::string> changedDuringSave;
    // SaveContext::cutOffWrites(): what a run cut off may have left.
    CutOffWrites cutOffWrites;
    // In order; a change here is settled: fully on the stick, or skipped.
    // Either way it leaves the pending list, since there is nothing left of
    // it to retry.
    QStringList appliedIds;
    // The part of appliedIds that did not do what it was staged for
    // (ChangeOutcome::skip); it may still have left a file behind. Kept
    // apart so the summary does not count it as done: a skip reported as a
    // repair let "1174 of 1174 tracks repaired" stand over a save whose
    // images had all become unreadable since the scan.
    QStringList skippedIds;
    // The part of skippedIds left alone as still to do
    // (ChangeOutcome::leaveAlone).
    QStringList leftAloneIds;
    // The part of skippedIds not written because of a damaged Engine row,
    // all of it in leftAloneIds too, as still to do: the change that met
    // it, rolled back, and the rest of its unit, never applied. Kept apart
    // for what the summary says of them: neither did the stick change
    // after the scan, nor was Sync unsure.
    QStringList damagedRowIds;
    // The part of skippedIds not written because the stick held something
    // else than they were chosen on (LeftAloneReason::ChangedSinceStaged):
    // their page can offer them again. Never one of damagedRowIds.
    QStringList changedSinceStagedIds;
    // The part of leftAloneIds the loop itself left alone and named in a
    // note: a row that names another file now (PendingChange::
    // rowsByNumber()). As PendingChange::notesWhyLeftAlone() for the summary.
    QStringList notedIds;
    // The change that failed, if any (it and everything after it stay
    // pending). When writing the rows the changes before had held for
    // export.pdb failed (SaveContext::landHeldWrites()), the last of those
    // changes, and `error` names them and says why the rows were not
    // written; empty when none had held any.
    QString failedId;
    QString error;           // empty unless a change or a finish hook failed
    // Everything landed, but a tidy-up after it did not -- a write-ahead
    // log that would not fold. Not an error: the changes ARE applied, and
    // reporting them as pending would have the user save again and apply
    // the same removals twice.
    QString warning;
    // SaveContext::addSummaryNote(), in order: said with the summary of a
    // save whose changes stand; empty after one that went back.
    QStringList notes;
    // SaveContext::addSummaryInfo(): informational sentences and the
    // clauses a toast says them in. Empty after a save that went back.
    QStringList info;
    QStringList infoClauses;
    bool cancelled = false;  // stopped between two changes on request
    // The save failed and everything it had written went back: the stick
    // is as it was before it, and every change is still pending. A save
    // lands whole or not at all; see SaveContext::rollBackSave().
    bool rolledBack = false;
    // The stick's write lock was held elsewhere, so nothing was written:
    // a caller that let go of it since may save again.
    bool stickBusy = false;
    // The save worker brought the catalog cache up to what it wrote, before
    // it let the background reads go again; LibraryEditSession only does
    // it after the worker when this is false.
    bool catalogCacheFollowedUp = false;
    // The save did not finish and may have left something on the stick,
    // whose note offers the way back (SaveContext::noteStands()).
    bool unfinished = false;
    // The stick did not take a flush of this save (#542): with no error the
    // changes are in, for all this computer knows. Its note stands and names
    // the records, and Undo Last Save stays on offer, as after a pull.
    // The same of one whose stick went before its last step (#619).
    bool inDoubt = false;
    // The same of an undo that has let go of a record it restored from
    // (SaveContext::undoRecordsReleased()), instead of inDoubt: it is not
    // offered again. The warning says what to look at.
    bool undoneInDoubt = false;
    // SaveContext::removedWithoutUndoCopy(): no earlier save is offered for
    // undo after this one, however it ended.
    bool removedWithoutUndoCopy = false;
    // SaveContext::wentWithoutUndoCopy(), whether it removed anything or not.
    bool wentWithoutUndoCopy = false;
    // SaveContext::replacedUnreadableNote(), for the click's next save.
    bool replacedUnreadableNote = false;
    std::vector<UndoableBackup> backups;
    // The files the save touched, as it last saw them: what a carry on
    // after an unfinished save compares the stick with (#232 S5).
    CarryOnStamps carryOnStamps;
    // Bytes freed by releasing old automatic backups after this save,
    // which only happens when the stick was below its headroom. Worth
    // surfacing because the user's undo history just got shorter -- but
    // never as "the stick is faster now": neither stick sampled supports
    // TRIM, so freeing space returns nothing to the flash controller.
    std::uint64_t bytesReleased = 0;
};

// The one save loop every session runs (worker thread): applies changes
// in order, checks the token between them, runs the finish hooks, and
// says exactly which changes landed. It lands whole or not at all: a
// change that fails, or a finish hook that cannot commit its scratch copy,
// sends every change of the save back (rolledBack) and reports all of them
// as still pending, so a retry re-applies them; the per-item writers are
// idempotent. A cancel is not a failure: the changes before it stand,
// and so do the rest of the units they belong to (changesACancelLetsLand()).
// The stages of a save, at info level: off unless asked for
// (QT_LOGGING_RULES="seabass.save.info=true"). The QML tests turn it on
// under GitLab CI, where a save on Tumbleweed sometimes never reports
// back (#144) and the log is the only way to see where it stopped.
Q_DECLARE_LOGGING_CATEGORY(lcSave)

// Whether a save of these changes leaves its undo copy out, as things are
// now: one that may (PendingChange::savesWithoutUndoCopy()), on a stick with
// no room for it (#471). False where the stick cannot be measured; the copy is
// tried then. What the page says before Save and what the save does both go
// by this. `targets`: all the copy would hold.
bool leavesOutUndoCopy(const std::vector<std::shared_ptr<PendingChange>> &changes,
                       const std::vector<BackupTarget> &targets, const SaveContext &ctx);
// The same before the save, which has not collected them yet.
bool wouldLeaveOutUndoCopy(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx);

// What is said of a save whose flush the stick did not take (#542), or whose
// stick went before its last step (#619): why, and what to do. `hasBackups`: this save's are there to go back to. The session,
// which knows whether edits are still staged after it, then puts
// PressUndoOverEdits for PressUndo: the button is called that.
inline constexpr const char *PressUndo =
    "then press Undo Last Save if something is missing or damaged, before you save again";
inline constexpr const char *PressUndoOverEdits =
    "then press Discard and Undo Last Save if something is missing or damaged, before you save again (it also discards "
    "the changes still staged)";
QString lostFlushText(const SaveContext &ctx, const std::vector<std::shared_ptr<PendingChange>> &changes, bool failed,
                      bool hasBackups);

SaveLoopResult runSaveLoop(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx);

// Tests: called on the save's thread right after each change of the loop
// has applied, with its id (a cancel pressed between two changes).
void setChangeAppliedHookForTesting(std::function<void(const QString &changeId, SaveContext &ctx)> hook);

// Which of changes[from..] a cancel arriving before changes[from] still
// lets land, given the unit keys of the changes that landed: those linked
// to one of them through PendingChange::unitKeys(), directly or through
// other changes still to come. Indexed like `changes`; false before `from`.
std::vector<bool> changesACancelLetsLand(const QStringList &landedKeys,
                                         const std::vector<std::shared_ptr<PendingChange>> &changes, size_t from);

}  // namespace seabass::gui
