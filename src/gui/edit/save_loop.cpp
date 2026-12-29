// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/path_key.hpp"
#include "gui/edit/save_loop.hpp"

#include <QSet>

#include "infrastructure/durable_file_write.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace seabass::gui
{

namespace
{

// Whether an Engine player on this stick would stay quiet about the
// rekordbox library right now: both libraries there, and Engine's record
// of the last import level with the sequence export.pdb carries. See
// infrastructure/engine/engine_import_state.hpp for the mechanism, which
// was measured on a Prime 4 and a Prime Go+.
bool importLevel(const infrastructure::engine::RekordboxImportState &state)
{
    return state.hasEngineLibrary && state.hasRekordboxLibrary && state.error.empty()
        && state.engineCounter == state.librarySequence;
}

// Issue #42. Rewriting export.pdb moves its sequence -- Clean Up and
// Repair do, measured against both committed fixtures -- and a player
// that sees the sequence move offers to import the rekordbox library
// over the Engine one on the next insert: "Existing playlist and track
// metadata will be overwritten." Seabass's own edit is not a new
// rekordbox export, and must not look like one.
//
// So when the two were level before this save and are not after it,
// the move was this save's, and the new sequence goes into Engine's
// Information row as one more change of the same save: backed up with
// it, undone with it, through the same Engine write session. Read from
// where the save's writes are, which until the finish hooks commit is a
// scratch copy, not the stick.
//
// Whatever they were before. This used to run only when the two were
// level already, so an import offer that was pending before Seabass
// touched the stick stayed pending; the thinking was that a rekordbox
// library which really had moved on was something the DJ might want
// imported. Sebastian, 2026-10-02: that prompt is the data loss Seabass
// exists to prevent. Accepting it replaces the Engine side, cues and
// pads included, and once Seabass has handled a stick there is nothing
// it would bring that Seabass did not carry, bar tracks rekordbox
// exported that Engine never saw, and importing those stays a deliberate
// choice from the player's own menu. So every save that has both
// catalogs leaves them level, and the player stays quiet.
//
// `roomCounted`: the save asked for the room to put Engine's database back
// before it started. If not, this looks for itself, and leaves the record
// alone where there is not enough (#470).
//
// Returns a warning when the step could not be made, never an error: by
// now every change the user asked for has landed.
QString keepImportLevel(SaveContext &ctx, bool wanted, bool roomCounted)
{
    if (!wanted) {
        return {};
    }
    const std::string rekordboxPath = ctx.rekordboxPath().toStdString();
    const std::string enginePath = ctx.enginePath().toStdString();
    const FormatWriteSession *rekordbox = existingFormatWriteSession(ctx, "rekordbox", rekordboxPath);
    const FormatWriteSession *engine = existingFormatWriteSession(ctx, "engine", enginePath);
    const auto after = infrastructure::engine::readRekordboxImportState(engine ? engine->writeRoot() : enginePath,
                                                                         rekordbox ? rekordbox->writeRoot()
                                                                                   : rekordboxPath);
    if (!after.hasEngineLibrary || !after.hasRekordboxLibrary || !after.error.empty() || importLevel(after)) {
        return {};
    }
    MarkRekordboxImportedChange keep(ctx.enginePath(), after.librarySequence);
    const QString failed = QStringLiteral(
        "export.pdb changed, and Engine could not be told this save made the change, so a Denon player may offer "
        "to import the rekordbox library over the Engine one. Library Health can mark it imported (%1)");
    try {
        const std::vector<BackupTarget> targets = keep.filesToBackup(ctx);
        if (!roomCounted && ctx.shortOfRoom(targets)) {
            return failed.arg(QStringLiteral("there is not enough room on the stick"));
        }
        ctx.backupAllNow(targets);
        ctx.beginChange(targets);
        const ChangeOutcome outcome = keep.apply(ctx);
        if (!outcome.ok) {
            const auto undoError = ctx.rollBackChange();
            return failed.arg(outcome.error + (undoError ? QStringLiteral("; ") + *undoError : QString()));
        }
        ctx.endChange();
    } catch (const std::exception &e) {
        const auto undoError = ctx.rollBackChange();
        return failed.arg(QString::fromUtf8(e.what()) + (undoError ? QStringLiteral("; ") + *undoError : QString()));
    }
    return {};
}

// `error` with what to do, where it was the save's own note that the stick
// did not take (#589). For a save that stopped and has nothing on the stick.
QString withWhatToDoForTheNote(const QString &error)
{
    if (!error.contains(QString::fromUtf8(NoteNotWritten))) {
        return error;
    }
    return error + (error.endsWith(QLatin1Char('.')) ? QStringLiteral(" ") : QStringLiteral(". "))
        + QStringLiteral("The save did not go on, and the libraries are as they were before it. Check that the stick has "
                         "some room free and can be written to, then save again.");
}

// After the finish hooks: the stick itself, not the scratch copies. The
// counter above is written before the hooks commit the rekordbox scratch
// copy, and runFinishHooks() carries on past a hook that fails -- so a
// commit of export.pdb that did not land (stick full, I/O error) would
// leave Engine at the new sequence and the pdb at the old one, which is
// Seabass arming the very prompt this exists to keep quiet. So whenever
// this save meant the two to end level, check what the stick now says
// and, if they are apart, put Engine at the sequence the pdb really has.
// Engine's database was backed up by the step above; this is a single
// row of it.
QString settleImportLevel(SaveContext &ctx)
{
    const auto now = infrastructure::engine::readRekordboxImportState(ctx.enginePath().toStdString(),
                                                                       ctx.rekordboxPath().toStdString());
    if (!now.hasEngineLibrary || !now.hasRekordboxLibrary || !now.error.empty() || importLevel(now)) {
        return {};
    }
    std::string error;
    if (infrastructure::engine::markRekordboxLibraryImported(ctx.enginePath().toStdString(), now.librarySequence,
                                                            &error)) {
        ctx.log().record("engine import counter: put back to " + std::to_string(now.librarySequence)
                         + " to match export.pdb as it landed");
        return {};
    }
    return QStringLiteral("Engine's record of the rekordbox import does not match export.pdb after this save, so "
                          "a Denon player may offer to import the rekordbox library over the Engine one. Library "
                          "Health can mark it imported (%1)")
        .arg(QString::fromStdString(error));
}

// What the save has to be able to put back: what its changes declare, and
// Engine's database where one writes it without saying so. Only the first of
// a batch declares it, and a cancelled save can leave the rest staged. Nor is
// it always a change: with the import record not level, keepImportLevel()
// writes it after any save. That one is not counted for a save that writes no
// library, which is how a full stick gets room. An undo asks for its own room.
std::vector<BackupTarget> filesTheSaveMayWrite(const std::vector<std::shared_ptr<PendingChange>> &changes,
                                               const std::vector<BackupTarget> &declared, bool mayWriteExportPdb,
                                               const SaveContext &ctx)
{
    std::vector<BackupTarget> mayWrite = declared;
    const bool undo = std::any_of(changes.begin(), changes.end(),
                                  [](const auto &change) { return change->id() == QLatin1String("undo:last-save"); });
    // Its own backup is made on the way: named by the change it would come
    // first, and bring Engine's database into the undo copy.
    if (!ctx.rekordboxPath().isEmpty()
        && std::any_of(changes.begin(), changes.end(), [](const auto &change) { return change->opensExportPdb(); })) {
        mayWrite.push_back({FormatWriteSession::databaseFileFor("rekordbox", ctx.rekordboxPath().toStdString()), std::string()});
    }
    if (ctx.enginePath().isEmpty() || undo) {
        return mayWrite;
    }
    bool engine = false;
    bool anyLibrary = false;
    for (const auto &change : changes) {
        const QStringList formats = change->formatsTouched();
        engine = engine || formats.contains(QStringLiteral("engine"));
        anyLibrary = anyLibrary || !formats.isEmpty();
    }
    if (!engine && anyLibrary && !ctx.rekordboxPath().isEmpty()) {
        const auto record = infrastructure::engine::readRekordboxImportState(ctx.enginePath().toStdString(),
                                                                             ctx.rekordboxPath().toStdString());
        engine = record.hasEngineLibrary && record.hasRekordboxLibrary && (mayWriteExportPdb || !importLevel(record));
    }
    if (engine) {
        mayWrite.push_back({FormatWriteSession::databaseFileFor("engine", ctx.enginePath().toStdString()), std::string()});
    }
    return mayWrite;
}

}  // namespace

// Linked through a change still to come too, because a playlist's
// membership change that holds a track already added to Engine holds the
// tracks not yet added as well, and without them it would fail and send
// the whole save back.
std::vector<bool> changesACancelLetsLand(const QStringList &landedKeys,
                                         const std::vector<std::shared_ptr<PendingChange>> &changes, size_t from)
{
    std::vector<bool> lands(changes.size(), false);
    std::vector<QStringList> keysOf(changes.size());
    for (size_t index = from; index < changes.size(); ++index) {
        keysOf[index] = changes[index]->unitKeys();
    }
    // Grown until nothing more joins: a change that shares a key with the
    // set lands, and brings its own keys into it.
    QSet<QString> unit(landedKeys.begin(), landedKeys.end());
    for (bool grew = true; grew;) {
        grew = false;
        for (size_t index = from; index < changes.size(); ++index) {
            if (lands[index]) {
                continue;
            }
            const QStringList &keys = keysOf[index];
            if (std::any_of(keys.begin(), keys.end(), [&unit](const QString &key) { return unit.contains(key); })) {
                lands[index] = true;
                unit.unite(QSet<QString>(keys.begin(), keys.end()));
                grew = true;
            }
        }
    }
    return lands;
}

SaveLoopResult runSaveLoop(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx)
{
    SaveLoopResult result;
    // Awake from the first backup to the last finish hook: a suspend halfway
    // through a save leaves the stick half-written. See SleepInhibitor.
    const auto keepAwake = SleepInhibitor::hold(QStringLiteral("Saving changes to a DJ library"));

    // Everything that can say what it will overwrite is backed up before
    // anything is applied, in one pass. Two reasons, and the ordering one
    // matters more than the speed: per-item backups meant the backup of
    // item 201 landed only after items 1 to 200 had already been
    // overwritten, so a crash in the middle left a save half-applied with
    // half a backup. Changes that cannot answer yet keep backing up as
    // they go, and backupOnce() skips whatever this already covered.
    // Both catalogs known: the save leaves the player's import record level
    // with export.pdb, whatever it was before (see keepImportLevel()).
    const bool importLevelWanted = !ctx.rekordboxPath().isEmpty() && !ctx.enginePath().isEmpty();

    std::vector<BackupTarget> upfront;
    std::vector<std::vector<BackupTarget>> declaredByChange;
    for (const auto &change : changes) {
        declaredByChange.push_back(change->filesToBackup(ctx));
        for (const auto &target : declaredByChange.back()) {
            upfront.push_back(target);
        }
    }

    // The stick's rekordbox baseline, read before anything is written: the
    // origin ledger after the commit needs to know whether it was current
    // now. And the file joins the backups, under the first record's label,
    // so Undo puts it back with the catalogs. Only when a change declared
    // something to back up; a save that declares nothing may still have its
    // ledger step move the record on after the commit (#404), and that step
    // backs the file up itself under "rekordbox-baseline". Undo Last Save is
    // kept out of the ledger step by its beforeSave
    // (noteRekordboxBaselineRecordedBySave), not by declaring nothing: it
    // puts the baseline back from the backup with export.pdb. A save
    // without a rekordbox path keeps out of it entirely.
    BaselineAtSaveStart baselineAtStart = readBaselineAtSaveStart(ctx);
    const std::string baselineLabel = upfront.empty() ? std::string("rekordbox-baseline") : upfront.front().label;
    if (baselineAtStart.exists && !upfront.empty()) {
        upfront.push_back({baselineAtStart.file, baselineLabel});
    }
    bool mayWriteExportPdb = importLevelWanted && upfront.empty();  // nothing declared: not known
    if (importLevelWanted && !upfront.empty()) {
        const std::string pdbKey = application::normalizedPathKey(
            FormatWriteSession::databaseFileFor("rekordbox", ctx.rekordboxPath().toStdString()));
        mayWriteExportPdb = std::any_of(upfront.begin(), upfront.end(), [&](const BackupTarget &target) {
            return application::normalizedPathKey(target.file) == pdbKey;
        });
    }

    // One save, one bar (#58): announced once, with everything it will
    // do in its total, and ticked through to the end. The three stretches
    // used to be three announcements, and a bar that fills, empties and
    // fills again reads as the save starting over, or as the first bar
    // having lied. The stretches are the undo copy (one unit per file,
    // known before the first copy), the items (one each), and the commit
    // at the end, which has no count of its own and is one unit the bar
    // sits just short of while it runs. The label says which stretch,
    // through ctx.status().
    const size_t backupUnits = ctx.countBackupFiles(upfront);
    const size_t total = backupUnits + changes.size() + 1;
    ctx.progress().start("Saving changes", total);

    // Room for the backup, but not to put the libraries back should a later
    // write fail (#470): looked at once the backup is made, as it is packed
    // and its size is known only then, and before anything else is written.
    // It goes again, so what it took is free once more and part of what is
    // needed.
    const std::vector<BackupTarget> mayWrite = filesTheSaveMayWrite(changes, upfront, mayWriteExportPdb, ctx);
    std::vector<ImageAdded> images;
    for (const auto &change : changes) {
        for (ImageAdded &image : change->imagesAdded()) {
            images.push_back(std::move(image));
        }
    }
    const auto refusedForRoom = [&] {
        const auto room = ctx.shortOfRoom(mayWrite, images);
        if (!room) {
            return false;
        }
        ctx.log().record("save: refused before anything was written: it could need " + std::to_string(room->needed)
                         + " bytes to be put back, the stick has " + std::to_string(room->free));
        ctx.discardBackupsTakenThisSave();
        const std::uint64_t free = std::max(
            infrastructure::backup::freeBytesIfKnown(pathFromUtf8(ctx.stickRoot())).value_or(room->free), room->free);
        result.error = QStringLiteral("Not saved: there is not enough room on the stick. This save needs %1 MB free, for "
                                      "its backup and to put everything back should a write fail, and %2 MB is free. "
                                      "Nothing was changed. Make room on the stick, then save again.")
                           .arg(megabytesText(room->needed + (free - room->free), true), megabytesText(free, false));
        ctx.progress().finish();
        return true;
    };
    if (upfront.empty() && refusedForRoom()) {
        return result;
    }
    if (!upfront.empty()) {
        // Not "Backing up": on Restore Metadata that read as the page doing
        // the opposite of what was asked. It is the copy Undo Last Save
        // restores from, and says so.
        ctx.status(QStringLiteral("Saving an undo copy"));
        try {
            ctx.backupAllNow(upfront, /*countFiles=*/true);
        } catch (const std::exception &e) {
            // Nothing has been written yet, so refusing here costs the
            // user nothing and protects everything. On a stick this full the
            // backup is most often what did not fit.
            if (!ctx.rekordboxPath().isEmpty() || !ctx.enginePath().isEmpty()) {
                ctx.log().record(std::string("save: could not back up before saving: ") + e.what());
            }
            if (refusedForRoom()) {
                return result;
            }
            result.error = withWhatToDoForTheNote(
                QStringLiteral("could not back up before saving: %1").arg(QString::fromUtf8(e.what())));
            ctx.progress().finish();
            return result;
        }
        if (refusedForRoom()) {
            return result;
        }
    }

    ctx.keepRoomToPutBack(mayWrite);

    // Before the first change, for every change: a record of what the save
    // did registers here, so a save stopped before it still records what
    // landed (PendingChange::beforeSave).
    for (const auto &change : changes) {
        change->beforeSave(ctx);
    }
    // export.pdb as it is before the first write, for the record of what
    // this save changed there (#457). After the beforeSave calls: Undo Last
    // Save and the page's own save say in theirs that the record is theirs.
    if (baselineAtStart.exists && !ctx.rekordboxBaselineRecordedBySave() && mayWriteExportPdb) {
        readRekordboxBeforeSave(ctx, baselineAtStart);
    }

    size_t done = 0;
    // The unit keys of every change that landed, and once a cancel has
    // arrived, which of the changes still to come belong to a unit one of
    // them started (changesACancelLetsLand()).
    QStringList landedKeys;
    std::vector<bool> finishesAUnit;
    for (size_t index = 0; index < changes.size(); ++index) {
        const auto &change = changes[index];
        // Between units only: the rest of a unit a cancel arrived inside
        // still lands, wherever it is staged (PendingChange::unitKeys()),
        // and nothing else does.
        if (ctx.cancel().cancelled()) {
            if (!result.cancelled) {
                result.cancelled = true;
                finishesAUnit = changesACancelLetsLand(landedKeys, changes, index);
            }
            if (!finishesAUnit[index]) {
                continue;
            }
        }
        ctx.status(change->subject());
        ChangeOutcome outcome;
        try {
            ctx.beginChange(declaredByChange[index]);
            outcome = change->apply(ctx);
        } catch (const std::system_error &e) {
            const bool full = e.code() == std::errc::no_space_on_device;
            outcome = ChangeOutcome::failure(
                full ? QStringLiteral("there is not enough room left on the stick, so make room on it first")
                     : QString::fromStdString(e.what()));
            if (full && !ctx.stickRoot().empty()) {
                // Its own words too: it may be the computer's temporary
                // folder that is full.
                ctx.log().record(std::string("save: ") + e.what());
            }
        } catch (const std::exception &e) {
            outcome = ChangeOutcome::failure(QString::fromStdString(e.what()));
        }
        if (!outcome.ok) {
            result.failedId = change->id();
            result.error = outcome.error.isEmpty() ? QStringLiteral("failed") : outcome.error;
            // The page shows this once and forgets it; the stick's own log
            // is what is left to read afterwards, next to whatever the
            // change had already written before it failed.
            if (!ctx.rekordboxPath().isEmpty() || !ctx.enginePath().isEmpty()) {
                ctx.log().record("save: stopped at \"" + change->description().toStdString()
                                 + "\": " + result.error.toStdString());
            }
            // Whatever the change had already written, in any catalog, goes
            // back: a file removed from Engine but still listed by rekordbox
            // is the one state a DJ cannot repair from the page. A file it
            // cannot put back is in the stick's log, and the save's own
            // rollback, below, starts from the copies taken before the save
            // and says what is left.
            ctx.rollBackChange();
            // And the changes before it go back too: the save lands whole
            // or not at all (SaveContext::rollBackSave(), below, once the
            // finish hooks have closed what they hold).
            ctx.markSaveFailed();
            break;
        }
        ctx.endChange();
        landedKeys << change->unitKeys();
        result.appliedIds << change->id();
        if (outcome.skipped) {
            result.skippedIds << change->id();
        }
        ctx.progress().tick(backupUnits + ++done);
    }

    // After a cancel: the changes that did land are committed by the
    // finish hooks below, and any of them may have moved the sequence. Not
    // after a failure, which goes back whole and so moved nothing.
    // "Mark as imported" in the same save carries the sequence from when
    // it was staged, and a repair later in the save may move the pdb past
    // it; the step below reads the sequence as the save left it.
    // Said before the steps that follow, not after: levelling the import
    // record backs Engine's database up again, and the finish hooks copy
    // scratch databases back onto the stick. With every item ticked and
    // the last track's name still showing, those seconds read as a hang.
    // No count of its own: it is the last unit of the one bar, which
    // stays one short of full until the stick is committed.
    ctx.status(QStringLiteral("Committing changes to the stick"));
    ctx.progress().tick(backupUnits + changes.size());
    const bool engineCounted = importLevelWanted
        && std::any_of(mayWrite.begin(), mayWrite.end(),
                       [key = application::normalizedPathKey(FormatWriteSession::databaseFileFor(
                            "engine", ctx.enginePath().toStdString()))](const BackupTarget &target) {
                           return application::normalizedPathKey(target.file) == key;
                       });
    // Cancelled before its first change: nothing is written on its behalf
    // either.
    const bool nothingRun = result.cancelled && result.appliedIds.isEmpty() && !ctx.saveFailed();
    const bool levelImport = importLevelWanted && !nothingRun;
    QString importWarning = ctx.saveFailed() ? QString() : keepImportLevel(ctx, levelImport, engineCounted);

    // ok means "the whole batch went through". A cancel hands the hooks
    // false, so a scratch copy commits what completed; a failed save
    // (ctx.saveFailed()) has it commit nothing.
    const auto finish = ctx.runFinishHooks(result.error.isEmpty() && !result.cancelled);
    if (finish.error) {
        // A commit that did not land: whatever the others committed, and
        // whatever the changes wrote straight onto the stick, goes back
        // with it, or the formats would disagree by exactly that commit.
        ctx.markSaveFailed();
    }
    std::optional<QString> rollbackError;
    if (ctx.saveFailed()) {
        rollbackError = ctx.rollBackSave();
        result.rolledBack = !rollbackError;
        // A change a cancel let land that then failed: nothing the cancel
        // would have kept was kept, so the save reads as the failure it is
        // and not as a cancel (the pages decide on `cancelled` first).
        result.cancelled = false;
        result.appliedIds.clear();
        result.skippedIds.clear();
    }
    // Only when nothing actually failed: a warning saying "the changes are
    // applied, do not save again" beside an error that clears appliedIds
    // would contradict itself.
    if (finish.warning && !ctx.saveFailed() && result.error.isEmpty()) {
        // Everything landed; a tidy-up did not. Said out loud, but the
        // changes stay applied -- clearing them would have the user save
        // the same removals twice.
        result.warning = *finish.warning;
    }
    if (levelImport && importWarning.isEmpty() && !ctx.saveFailed()) {
        importWarning = settleImportLevel(ctx);
    }

    // The records of what the save did, read from the stick as the save
    // left it: the after-commit hooks (the page's baseline), then, unless a
    // change of this save recorded the baseline itself, the origin ledger.
    // Warnings, never failures: everything they report on has landed.
    QStringList afterCommitWarnings;
    {
        SaveContext::AfterCommit after;
        if (!ctx.saveFailed()) {
            after.appliedIds = result.appliedIds;
            after.skippedIds = result.skippedIds;
        }
        after.succeeded = result.error.isEmpty() && !result.cancelled && !ctx.saveFailed();
        for (const auto &change : changes) {
            if (after.appliedIds.contains(change->id()) && !after.skippedIds.contains(change->id())) {
                for (auto &write : change->rekordboxWrites()) {
                    after.rekordboxWrites.push_back(std::move(write));
                }
            }
        }
        for (const QString &warning : ctx.runAfterCommitHooks(after)) {
            afterCommitWarnings << warning;
        }
        if (!ctx.rekordboxBaselineRecordedBySave() && !nothingRun) {
            const QString ledger = recordOriginLedger(ctx, baselineAtStart, after, baselineLabel);
            if (!ledger.isEmpty()) {
                ctx.log().record("save: " + ledger.toStdString());
                afterCommitWarnings << ledger;
            }
        }
    }
    // Last, after every backup of this save, its hooks' own included.
    logRecordInStep(ctx, baselineAtStart, !rollbackError);
    // Everything this save left for the kernel to write later (the backup
    // archive, the log) is written now, while the dialog still says the
    // stick is being committed, and not at eject. See flushFilesystemOf().
    if (const std::string stick = ctx.stickRoot(); !stick.empty()) {
        infrastructure::flushFilesystemOf(stick);
    }
    if (!importWarning.isEmpty() && !finish.error && result.error.isEmpty()) {
        result.warning = result.warning.isEmpty() ? importWarning : result.warning + QStringLiteral("; ") + importWarning;
    }
    for (const QString &warning : afterCommitWarnings) {
        // Beside an error it joins the error, as the import warning does.
        if (!finish.error && result.error.isEmpty()) {
            result.warning = result.warning.isEmpty() ? warning : result.warning + QStringLiteral("; ") + warning;
        }
    }
    if (!finish.error && result.error.isEmpty() && !ctx.warningsAfterSave().isEmpty()) {
        const QString skipped = ctx.warningsAfterSave().join(QStringLiteral(" "));
        result.warning = result.warning.isEmpty() ? skipped : skipped + QStringLiteral(" ") + result.warning;
    }
    if (finish.error) {
        // Whatever the hooks were committing did not land: report every
        // change as still pending rather than guess which did.
        result.appliedIds.clear();
        result.skippedIds.clear();
        if (result.error.isEmpty()) {
            result.error = *finish.error;
        }
    }
    // Beside an error it is part of the error: a warning next to one is
    // dropped above, and this one is worth reading.
    if (!importWarning.isEmpty() && !result.error.isEmpty()) {
        result.error += QStringLiteral("; ") + importWarning;
    }
    if (!result.error.isEmpty()) {
        for (const QString &warning : afterCommitWarnings) {
            result.error += QStringLiteral("; ") + warning;
        }
    }
    if (ctx.saveFailed()) {
        if (rollbackError) {
            // The one case a failed save leaves something written: the
            // backup records are the way back, so they stay, and the note
            // on the stick keeps Undo Last Save on offer. Which libraries
            // are changed is what a DJ needs to know now (#470); the file
            // and the reason are in the stick's log.
            const bool undo = std::any_of(changes.begin(), changes.end(), [](const auto &change) {
                return change->id() == QLatin1String("undo:last-save");
            });
            const QString thisSave = undo ? QStringLiteral("this undo") : QStringLiteral("this save");
            QString left = ctx.notPutBack();
            if (left.isEmpty()) {
                left = QStringLiteral("The libraries");
            }
            if (result.error.endsWith(QLatin1Char('.'))) {
                result.error.chop(1);
            }
            result.error += QStringLiteral(". Putting the stick back as it was before %1 failed. %2 may still hold what "
                                           "%1 wrote; the other library files are as they were before it.")
                                .arg(thisSave, left.left(1).toUpper() + left.mid(1));
            if (undo) {
                result.error += QStringLiteral(" The backup is kept. Make sure that the stick is plugged in and has some "
                                               "room free, then press Undo Last Save again before you close Seabass.");
            } else if (ctx.hasBackup()) {
                // Saved again first, the undo would go back only to what
                // this save left.
                result.error += QStringLiteral(" The backup is kept. Make sure that the stick is plugged in and has some "
                                               "room free, then press Discard and Undo Last Save. It discards your changes "
                                               "and restores this save's backup. Don't save again before that.");
            }
        } else {
            // Everything went back, so the records this save took are
            // copies of a stick that never changed. Round 5 found one left
            // on a stick too full to save to: a complete record, taking
            // the space the save had just been refused for.
            ctx.discardBackupsTakenThisSave();
            result.error = withWhatToDoForTheNote(result.error);
        }
    } else if (nothingRun) {
        // Its undo copy is of no use to anybody, and its note would offer
        // an undo of a save that changed nothing.
        ctx.discardBackupsTakenThisSave();
    }
    // Only after the whole batch went through, and only if the stick is
    // actually tight. On a failure or a cancel the backups are the thing
    // that saves you, so nothing is released then; and while there is
    // room, a backup is worth far more than the space it takes.
    //
    // Deliberately not reported as a step or an error: this is Seabass
    // tidying up after itself, and a save that succeeded must not look
    // like it half-failed because a cleanup could not get the lock.
    if (result.error.isEmpty() && !result.cancelled) {
        result.bytesReleased = ctx.releaseAutomaticBackupsIfTight();
    }

    ctx.progress().tick(total);
    ctx.progress().finish();
    result.backups = ctx.takeBackups();
    return result;
}

}  // namespace seabass::gui
