// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/save_loop.hpp"
#include "gui/edit/save_activity.hpp"
#include "gui/edit/stick_full.hpp"

#include <QElapsedTimer>
#include <QSet>

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/genres_after_commit.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/product_names.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace seabass::gui
{

Q_LOGGING_CATEGORY(lcSave, "seabass.save", QtWarningMsg)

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
// Returns a warning when the step could not be made, never an error: by
// now every change the user asked for has landed. `roomCounted`: the save
// looked at the room for Engine's database before it began; where it did not
// (an undo, a save that writes no library), this looks now, as it backs that
// database up and has to be able to put it back.
QString keepImportLevel(SaveContext &ctx, bool wanted, bool roomCounted)
{
    if (!wanted) {
        return {};
    }
    const std::string rekordboxPath = ctx.rekordboxPath().toStdString();
    const std::string enginePath = ctx.enginePath().toStdString();
    const FormatWriteSession *rekordbox = existingFormatWriteSession(ctx, "rekordbox", rekordboxPath);
    const FormatWriteSession *engine = existingFormatWriteSession(ctx, "engine", enginePath);
    // What this save has written. Read as any reader does, from a copy
    // where a read-only open would write beside m.db (a WAL-mode one gets
    // -shm and -wal): without an Engine session this is the stick itself,
    // whose Engine side the save may not touch at all. The copy is fresh:
    // it is used only while its stamp matches the file, and its read hold
    // lets this save's own thread by (#110).
    const auto after = infrastructure::engine::readRekordboxImportState(engine ? engine->writeRoot() : enginePath,
                                                                         rekordbox ? rekordbox->writeRoot()
                                                                                   : rekordboxPath,
                                                                         infrastructure::ReadFor::Reading);
    // Not read: settleImportLevel() looks again at the end, and says so if
    // it still cannot.
    if (!after.hasEngineLibrary || !after.hasRekordboxLibrary || !after.error.empty() || importLevel(after)) {
        return {};
    }
    MarkRekordboxImportedChange keep(ctx.enginePath(), after.librarySequence);
    const QString failed = QStringLiteral(
        "export.pdb changed, and Engine could not be told this save made the change, so a Denon player may offer "
        "to import the rekordbox library over the Engine one. Library Health can mark it imported (%1)");
    try {
        const std::vector<BackupTarget> targets = keep.filesToBackup(ctx);
        if (!roomCounted && ctx.shortOfRoomToPutBack(targets, /*withUndoCopy=*/true)) {
            return failed.arg(QStringLiteral("not enough room on the stick"));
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
    const QString note = QString::fromUtf8(NoteNotWritten);
    if (!error.contains(note)) {
        return error;
    }
    return error + (error.endsWith(QLatin1Char('.')) ? QStringLiteral(" ") : QStringLiteral(". "))
        + QStringLiteral("The save did not go on, and the libraries are as they were before it. ")
        + (error.contains(note + QString::fromUtf8(NoteNotWrittenFull))
               ? QStringLiteral("Make room on the stick, then save again.")
               : QStringLiteral("Check that the stick can be written to, then save again."));
}

// What to do after a flush the stick did not take (#542). Without the full
// stop; empty where the session says it (Carry On's put-back).
QString afterLostFlush(const SaveContext &ctx, const std::vector<std::shared_ptr<PendingChange>> &changes, bool failed,
                       bool hasBackups)
{
    const QString replug = QString::fromStdString(ctx.replugText());
    if (const auto *undo = changes.empty() ? nullptr : dynamic_cast<const RestoreBackupsChange *>(changes.front().get())) {
        if (ctx.undoRecordsReleased()) {
            return replug + QStringLiteral(", then check that nothing is missing")
                + (undo->isCarryOnsPutBack() ? QStringLiteral(" before you save again") : QString());
        }
        return undo->isCarryOnsPutBack() ? QString() : replug + QStringLiteral(", then press Undo Last Save again");
    }
    const bool canUndo = hasBackups && !ctx.removedWithoutUndoCopy();
    if (failed) {
        return replug + (canUndo ? QStringLiteral(", then press Discard and Undo Last Save. It discards your changes and "
                                                  "restores this save's backup")
                                 : QStringLiteral(", then save again"));
    }
    return replug + QStringLiteral(", ")
        + (canUndo ? QString::fromUtf8(PressUndo) : QStringLiteral("then check that nothing is missing"));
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
//
// `mayWrite` false: another program changed Engine's database while the save
// waited (#514). Nothing is written into it then, not even this row, which in
// WAL mode would go into Seabass's log over that program's database; where
// the two are apart, that is said.
QString settleImportLevel(SaveContext &ctx, bool mayWrite)
{
    // From a copy where a read-only open would write beside m.db, as in
    // keepImportLevel(): only markRekordboxLibraryImported() below writes.
    const auto now = infrastructure::engine::readRekordboxImportState(ctx.enginePath().toStdString(),
                                                                       ctx.rekordboxPath().toStdString(),
                                                                       infrastructure::ReadFor::Reading);
    // A library that is there and cannot be read is said, never taken for
    // none: the player may then offer an import over the Engine side. One
    // truly absent has no prompt to keep quiet.
    if (!now.error.empty() && now.hasEngineLibrary && (now.hasRekordboxLibrary || now.rekordboxLibraryUnreadable)) {
        ctx.log().record("engine import counter: could not be checked after the save: " + now.error);
        // This save need not have moved export.pdb: said so it holds either way.
        return QStringLiteral("Seabass could not check whether Engine and the rekordbox library still match after this "
                              "save (%1), so a Denon player may offer to import the rekordbox library over the Engine "
                              "one. Choose No there, and look at Library Health")
            .arg(QString::fromStdString(now.error));
    }
    if (!now.hasEngineLibrary || !now.hasRekordboxLibrary || !now.error.empty() || importLevel(now)) {
        return {};
    }
    const QString notLevel = QStringLiteral(
        "Engine's record of the rekordbox import does not match export.pdb after this save, so a Denon player may "
        "offer to import the rekordbox library over the Engine one. Library Health can mark it imported (%1)");
    if (!mayWrite) {
        ctx.log().record("engine import counter: left at " + std::to_string(now.engineCounter)
                         + ", apart from export.pdb's " + std::to_string(now.librarySequence)
                         + ": another program changed m.db during this save");
        const std::string database = FormatWriteSession::databaseFileFor("engine", ctx.enginePath().toStdString());
        return notLevel.arg(ctx.onlyMayHaveChanged({database})
                                ? QStringLiteral("another program had the Engine library open during this save and may have changed it")
                                : QStringLiteral("another program changed the Engine library during this save"));
    }
    std::string error;
    if (infrastructure::engine::markRekordboxLibraryImported(ctx.enginePath().toStdString(), now.librarySequence,
                                                            &error)) {
        // Written straight into the stick's m.db, after every hook and
        // outside any change, so nothing else notes it for the row
        // waveform cache. The data has landed: a note that fails only
        // costs a stale strip, never the save.
        try {
            infrastructure::noteAnalysisFileWritten(
                FormatWriteSession::databaseFileFor("engine", ctx.enginePath().toStdString()));
        } catch (...) {
        }
        ctx.log().record("engine import counter: put back to " + std::to_string(now.librarySequence)
                         + " to match export.pdb as it landed");
        return {};
    }
    return notLevel.arg(QString::fromStdString(error));
}

// What #514 adds to a warning where another program changed a library
// during the save: a library Seabass's own log may have been played into as
// a connection closed, and a change log that stays beside one and may no
// longer fit it; then the one thing to do, with its price. Empty when
// neither is so. `newOnly`: a rollback has said olderLogsBeside() and
// maybeOlderLogsBeside() in its own words already, and names Undo itself.
// `maybe`: whether that program wrote anything is not known (#543).
QString besideOthersSaid(const SaveContext &ctx, bool newOnly = false, bool maybe = false)
{
    QString said;
    bool several = false;
    if (const QString notKept = ctx.logsNotKeptOut(&several); !notKept.isEmpty()) {
        said += QStringLiteral(" Seabass may have written its own change log into %1 as it closed %2, so %3 may be "
                               "damaged.")
                    .arg(notKept, several ? QStringLiteral("them") : QStringLiteral("it"),
                         several ? QStringLiteral("the libraries") : QStringLiteral("the library"));
    }
    if (const QString stays = ctx.logsStayBesideOthers(newOnly, &several); !stays.isEmpty()) {
        said += several ? QStringLiteral(" Change logs are still beside %1 and may no longer fit them.").arg(stays)
                        : QStringLiteral(" A change log is still beside %1 and may no longer fit it.").arg(stays);
    }
    if (!said.isEmpty() && !newOnly) {
        said += QStringLiteral(" To be safe, press Undo Last Save before you save again; it also removes %1 the other "
                               "program wrote.")
                    .arg(maybe ? QStringLiteral("anything") : QStringLiteral("what"));
    }
    return said;
}

bool allSaveWithoutUndoCopy(const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    return !changes.empty() && std::all_of(changes.begin(), changes.end(), [](const auto &change) {
        return change->savesWithoutUndoCopy();
    });
}

}  // namespace

QString lostFlushText(const SaveContext &ctx, const std::vector<std::shared_ptr<PendingChange>> &changes, bool failed,
                      bool hasBackups)
{
    // Without a lost flush the stick went before the end (#619).
    const bool undo = !changes.empty() && dynamic_cast<const RestoreBackupsChange *>(changes.front().get());
    const QString why = ctx.aFlushWasLost() ? QString::fromStdString(ctx.notTakenText())
        : undo ? QStringLiteral("This USB Stick was removed before everything was put back, so some of it may be missing there")
               : QStringLiteral("This USB Stick was removed before this save was finished, so some of it may be missing there");
    const QString toDo = afterLostFlush(ctx, changes, failed, hasBackups);
    return toDo.isEmpty() ? why : why + QStringLiteral(". ") + toDo + QLatin1Char('.');
}

bool leavesOutUndoCopy(const std::vector<std::shared_ptr<PendingChange>> &changes,
                       const std::vector<BackupTarget> &targets, const SaveContext &ctx)
{
    return allSaveWithoutUndoCopy(changes) && ctx.shortOfRoomForUndoCopy(targets);
}

bool wouldLeaveOutUndoCopy(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx)
{
    if (!allSaveWithoutUndoCopy(changes)) {
        return false;
    }
    std::vector<BackupTarget> targets;
    for (const auto &change : changes) {
        for (const BackupTarget &target : change->filesToBackup(ctx)) {
            targets.push_back(target);
        }
    }
    // As the save adds it: see readBaselineAtSaveStart().
    if (!ctx.rekordboxPath().isEmpty() && !targets.empty()) {
        targets.push_back({pathToUtf8(infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(ctx.stickRoot()))),
                           targets.front().label});
    }
    return leavesOutUndoCopy(changes, targets, ctx);
}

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

namespace
{
std::function<void(const QString &, SaveContext &)> &changeAppliedHookForTesting()
{
    static std::function<void(const QString &, SaveContext &)> hook;
    return hook;
}
}  // namespace

void setChangeAppliedHookForTesting(std::function<void(const QString &changeId, SaveContext &ctx)> hook)
{
    changeAppliedHookForTesting() = std::move(hook);
}

namespace
{
// PendingChange::atTheEnd() of the changes that applied, before anything
// goes by what the save did.
void settleAtTheEnd(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx, SaveLoopResult &result)
{
    const QSet<QString> applied(result.appliedIds.begin(), result.appliedIds.end());
    const QSet<QString> skipped(result.skippedIds.begin(), result.skippedIds.end());
    QStringList notReached;
    for (const auto &change : changes) {
        if (!applied.contains(change->id())) {
            notReached << change->id();
        }
    }
    for (const auto &change : changes) {
        const QString id = change->id();
        if (!applied.contains(id) || skipped.contains(id)) {
            continue;
        }
        switch (change->atTheEnd(ctx, notReached)) {
        case PendingChange::AtTheEnd::AsApplied:
            break;
        case PendingChange::AtTheEnd::LeftAlone:
            result.leftAloneIds << id;
            result.skippedIds << id;
            break;
        case PendingChange::AtTheEnd::Skipped:
            result.skippedIds << id;
            break;
        case PendingChange::AtTheEnd::StillToDo:
            result.appliedIds.removeAll(id);
            break;
        }
    }
}
}  // namespace

namespace
{
// Whether a row's file is the one the page showed. Some pages have it with
// every link on the way resolved (the audits do), the rows never: the disk is
// asked only where the two are spelled differently.
bool isTheFile(const std::string &now, const std::string &shown)
{
    if (now.empty() || application::samePath(now, shown)) {
        return !now.empty();
    }
    try {
        const auto resolved = [](const std::string &path) {
            return pathToUtf8(std::filesystem::weakly_canonical(pathFromUtf8(path)));
        };
        return application::samePath(resolved(now), resolved(shown));
    } catch (const std::exception &) {
        return false;
    }
}

// By change id: the library in which a row the change goes by the number of
// (PendingChange::rowsByNumber()) names another file than the page showed
// (#626). Asked before anything is written. A library that cannot be read,
// and a row that is gone, are left to the change's own look.
std::map<QString, std::string> onAnotherTracksRow(const std::vector<std::shared_ptr<PendingChange>> &changes,
                                                  SaveContext &ctx)
{
    std::map<std::pair<std::string, std::string>, std::map<std::string, std::string>> filesOf;
    std::map<QString, std::string> found;
    for (const auto &change : changes) {
        for (const PendingChange::NumberedRow &row : change->rowsByNumber()) {
            if (row.catalog.empty() || row.sourceId.empty() || row.filePath.empty()) {
                continue;
            }
            const auto [library, unread] = filesOf.try_emplace({row.format, row.catalog});
            if (unread) {
                try {
                    for (auto &[id, file] : filesNamedNow(ctx, row.format, row.catalog, NumbersOf::EveryRow)) {
                        library->second.emplace(std::to_string(id), std::move(file));
                    }
                } catch (const std::exception &e) {
                    ctx.log().record("save: the files of " + row.format + "'s rows were not compared: " + e.what());
                }
            }
            const auto now = library->second.find(row.sourceId);
            if (now == library->second.end() || isTheFile(now->second, row.filePath)) {
                continue;
            }
            found.emplace(change->id(), row.format);
            ctx.log().record("save: \"" + change->description().toStdString() + "\" was for " + row.filePath + ", but row "
                             + row.sourceId + " of " + row.format + " is " + (now->second.empty() ? "without a file" : now->second)
                             + " now");
            break;
        }
    }
    return found;
}
}  // namespace

SaveLoopResult runSaveLoop(const std::vector<std::shared_ptr<PendingChange>> &changes, SaveContext &ctx)
{
    SaveLoopResult result;
    qCInfo(lcSave) << "loop: start," << changes.size() << "change(s)";
    save_activity::stage(QStringLiteral("loop: start"));
    const auto keepAwake = SleepInhibitor::hold(QStringLiteral("Saving changes to a DJ library"));
    // Awake from the first backup to the last finish hook: a suspend halfway
    // through a save leaves the stick half-written. See SleepInhibitor.
    qCInfo(lcSave) << "loop: awake held";
    save_activity::stage(QStringLiteral("loop: awake held"));
    SaveContext::WaitWatch watch(ctx);
    // What this thread writes durably, kept for Undo Last Save (#413).
    const infrastructure::ObservedDurableWrites observed(ctx.writeObserver());

    for (const auto &change : changes) {
        if (result.error = change->refusalBeforeSave(ctx); !result.error.isEmpty()) {
            return result;
        }
        // Cancelled while they were asked: nothing is written, and the undo
        // copy is not begun.
        if (ctx.cancel().cancelled()) {
            result.cancelled = true;
            result.notes = ctx.summaryNotes();
            return result;
        }
    }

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
    // something to back up: a save that declares nothing up front may still
    // have its ledger step move the record on after the commit (#404), and
    // that step backs the file up itself under "rekordbox-baseline". Undo
    // Last Save is kept out of the ledger step by its beforeSave
    // (noteRekordboxBaselineRecordedBySave), not by declaring nothing: it
    // puts the baseline back from the backup with export.pdb. A save
    // without a rekordbox path keeps out of it entirely.
    BaselineAtSaveStart baselineAtStart = readBaselineAtSaveStart(ctx);
    const std::string baselineLabel = upfront.empty() ? std::string("rekordbox-baseline") : upfront.front().label;
    if (baselineAtStart.exists && !upfront.empty()) {
        upfront.push_back({baselineAtStart.file, baselineLabel});
    }
    // Its companion (#368) the same way, so Undo never puts back one of the
    // two without the other. A save that writes the companion and finds
    // none also declares it itself, as absent (removeOnRestoreIfAbsent).
    if (!baselineAtStart.moreFile.empty() && !upfront.empty()) {
        upfront.push_back({baselineAtStart.moreFile, baselineLabel});
    }
    // The Engine database keepImportLevel() writes after the changes, when
    // this save declares export.pdb: a write there moves its sequence on, so
    // the import record is no longer level and the step runs. Backed up here
    // under the same first label, it is one undo copy with the rest, and the
    // step's own backup finds it done instead of opening a second record.
    // A save that writes export.pdb without declaring it still gets the
    // step's own backup.
    bool mayWriteExportPdb = importLevelWanted && upfront.empty();  // nothing declared: not known
    if (importLevelWanted && !upfront.empty()) {
        const std::string pdbKey = application::normalizedPathKey(
            FormatWriteSession::databaseFileFor("rekordbox", ctx.rekordboxPath().toStdString()));
        const bool writesExportPdb = std::any_of(upfront.begin(), upfront.end(), [&](const BackupTarget &target) {
            return application::normalizedPathKey(target.file) == pdbKey;
        });
        mayWriteExportPdb = writesExportPdb;
        if (writesExportPdb) {
            for (const BackupTarget &target : MarkRekordboxImportedChange(ctx.enginePath(), 0).filesToBackup(ctx)) {
                upfront.push_back({target.file, baselineLabel});
            }
        }
    }

    // One save, one bar (#58): announced once, with everything it will
    // do in its total, and ticked through to the end. The three stretches
    // used to be three announcements, and a bar that fills, empties and
    // fills again reads as the save starting over, or as the first bar
    // having lied. The stretches are the undo copy (one unit per chunk a
    // file holds, rounded up and at least one, known before the first
    // copy: most of it is a few large database files, and one unit per
    // file left the bar standing still for the whole of each, #345),
    // the items (one step each), and the commit at the end, which has no count
    // of its own and is one step the bar sits just short of while it
    // runs. The label says which stretch, through ctx.status().
    //
    // The items and the commit share a stretch at least as long as the
    // copy's, cut in equal steps: counted one unit each next to a copy of
    // a few hundred MB, they got a sliver at the end of a bar the copy had
    // filled. An undo copy that runs alongside the changes ticks nothing
    // while it copies, so there the items and the commit share the whole
    // bar; counted as a stretch of its own, the copy made the first item
    // jump the bar most of the way (#345).
    const size_t backupUnits = static_cast<size_t>(ctx.countBackupUnits(upfront));
    const size_t steps = changes.size() + 1;
    const size_t stepUnits = backupUnits == 0 ? 1 : std::max<size_t>(1, (backupUnits + steps - 1) / steps);
    const size_t total = backupUnits + stepUnits * steps;
    size_t itemsFrom = backupUnits;
    const auto itemsTick = [&](size_t itemsDone) {
        return itemsFrom + itemsDone * (total - itemsFrom) / steps;
    };
    ctx.progress().start("Saving changes", total);

    // What the save has to be able to put back. Every Engine write is in one
    // database, which not every change that writes it declares: only the first
    // of a batch does, and a cancelled save can leave the rest staged. An undo
    // is not among these: it asks for its own room.
    std::vector<BackupTarget> mayWrite = upfront;
    const std::string engineDatabase = ctx.enginePath().isEmpty()
        ? std::string()
        : FormatWriteSession::databaseFileFor("engine", ctx.enginePath().toStdString());
    if (!ctx.enginePath().isEmpty() && std::any_of(changes.begin(), changes.end(), [](const auto &change) {
            return change->formatsTouched().contains(QLatin1String("engine"))
                && !dynamic_cast<const RestoreBackupsChange *>(change.get());
        })) {
        // The covers a repair keeps in it are larger than all its rows. Each
        // brings its row and the links of its pages along.
        std::map<std::string, std::uint64_t> images;
        for (const auto &change : changes) {
            change->imagesForEngineDatabase(images);
        }
        std::uint64_t added = 0;
        for (const auto &[name, bytes] : images) {
            added += bytes + bytes / 256 + 4096;
        }
        mayWrite.push_back({engineDatabase, std::string(), false, added});
    }
    // Its own backup is made on the way: named above it would come first, and
    // bring Engine's database into the undo copy.
    if (!ctx.rekordboxPath().isEmpty()
        && std::any_of(changes.begin(), changes.end(), [](const auto &change) { return change->opensExportPdb(); })) {
        mayWrite.push_back({FormatWriteSession::databaseFileFor("rekordbox", ctx.rekordboxPath().toStdString()), std::string()});
    }
    const auto engineCounted = [&] {
        const std::string key = application::normalizedPathKey(engineDatabase);
        return std::any_of(mayWrite.begin(), mayWrite.end(), [&key](const BackupTarget &target) {
            return application::normalizedPathKey(target.file) == key;
        });
    };
    // Nor is it always a change that writes it: with the import record not
    // level already, keepImportLevel() does so after any save, one of cues
    // alone too. Not counted for a save that writes no library: that is how a
    // full stick gets room, and the step then looks for itself.
    if (importLevelWanted && !engineCounted() && std::any_of(changes.begin(), changes.end(), [](const auto &change) {
            return !change->formatsTouched().isEmpty() && !dynamic_cast<const RestoreBackupsChange *>(change.get());
        })) {
        const auto record = infrastructure::engine::readRekordboxImportState(ctx.enginePath().toStdString(),
                                                                             ctx.rekordboxPath().toStdString());
        if (record.hasEngineLibrary && record.hasRekordboxLibrary && !importLevel(record)) {
            mayWrite.push_back({engineDatabase, std::string()});
        }
    }
    // Room for the backup, but not to put the libraries back should a later
    // write fail (#470). Files still to be copied are counted too. The backup
    // goes, so what it took is free again and part of what is needed.
    //
    // Every save of a page comes through here, one in the background too. Not
    // held to it: an undo and a put back (they ask for their own room), and
    // what writes no database, as Free Up Space, for which this is 0. Outside
    // of this loop: restoring or copying a whole stick and creating a library
    // (each looks after its own room), formatting, and seabass-cli, which
    // asks for the same room and puts back by itself (cli/undoable_write.hpp).
    const auto refusedForRoom = [&] {
        const auto room = ctx.shortOfRoomToPutBack(mayWrite, /*withUndoCopy=*/true);
        if (!room) {
            return false;
        }
        ctx.log().record("save: refused before anything was written: putting it back could need "
                         + std::to_string(room->needed) + " bytes, the stick has " + std::to_string(room->free));
        ctx.discardBackupsTakenThisSave();
        ctx.noteAsBeforeSave();
        const std::uint64_t free = std::max(
            infrastructure::backup::availableBytes(pathFromUtf8(ctx.stickRoot())).value_or(room->free), room->free);
        result.error = QString::fromStdString(shortOfRoomMessage(room->needed + (free - room->free), free));
        result.noRoom = true;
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
        qCInfo(lcSave) << "loop: undo copy," << backupUnits << "unit(s)";
        save_activity::stage(QStringLiteral("loop: undo copy"));
        // A save of playlist edits alone writes the stick's databases only
        // from local scratch copies, at its commit, or straight on after
        // the copy is joined (FormatWriteSession): so its undo copy can be
        // taken while the changes are applied, instead of before. It is
        // joined before anything of the stick's own is written, and once
        // more after the last change, below.
        const bool playlistEditsAlone = std::all_of(changes.begin(), changes.end(), [](const auto &change) {
            if (change->playlistEdited().isEmpty()) {
                return false;
            }
            const QStringList formats = change->formatsTouched();
            return std::all_of(formats.begin(), formats.end(), [](const QString &format) {
                return format == QLatin1String("rekordbox") || format == QLatin1String("engine")
                    || format == QLatin1String("onelibrary");
            });
        });
        const auto goOnWithoutUndoCopy = [&ctx] {
            ctx.goOnWithoutUndoCopy();
            ctx.log().record("save: goes on without an undo copy, to make room");
            ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
                if (after.appliedIds.size() > after.skippedIds.size()) {
                    ctx.addSummaryNote(QStringLiteral("The stick had no room for a copy of Seabass's own lists, so this "
                                                      "was done without one. Undo Last Save could not have brought back "
                                                      "what was removed in any case."));
                }
            });
        };
        try {
            // Alongside only with room for the copy and for putting the save
            // back, both certain now: with less, the copy is made first and
            // the room looked at after it.
            if (leavesOutUndoCopy(changes, mayWrite, ctx)) {
                goOnWithoutUndoCopy();  // not tried: the page has said so
            } else if (playlistEditsAlone && !ctx.shortOfRoomToPutBack(mayWrite, /*withUndoCopy=*/true)
                       && ctx.startUndoCopyInBackground(upfront)) {
                itemsFrom = 0;
                qCInfo(lcSave) << "loop: undo copy runs alongside the changes";
                save_activity::stage(QStringLiteral("loop: undo copy runs alongside the changes"));
            } else {
                ctx.backupAllNow(upfront, /*tickProgress=*/true, backupUnits);
                ctx.stopIfAFlushWasLost(/*nothingWritten=*/true);
                qCInfo(lcSave) << "loop: undo copy done";
                save_activity::stage(QStringLiteral("loop: undo copy done"));
                if (refusedForRoom()) {
                    return result;
                }
            }
        } catch (const StickDidNotTakeIt &e) {
            ctx.log().record(std::string("save: ") + e.what());
            ctx.discardBackupsTakenThisSave();
            ctx.noteAsBeforeSave();
            result.error = QString::fromUtf8(e.what());
            ctx.progress().finish();
            return result;
        } catch (const std::exception &e) {
            // Nothing has been written yet, so refusing here costs the
            // user nothing and protects everything.
            // The undo copy's own failure already carries the prefix.
            const std::string what = e.what();
            const std::string prefix = "could not back up before saving: ";
            const std::string why = what.rfind(prefix, 0) == 0 ? what : prefix + what;
            ctx.log().record("save: " + why);
            result.noRoom = isStickFull(e);
            // Free Up Space goes on (#471): it is how a full stick gets room.
            if (!result.noRoom || !allSaveWithoutUndoCopy(changes)) {
                const auto room = result.noRoom ? ctx.shortOfRoomForUndoCopy(mayWrite) : std::nullopt;
                result.error = !result.noRoom ? withWhatToDoForTheNote(QString::fromUtf8(why))
                    : QString::fromStdString(room ? stickFullMessage(room->needed, room->free) : stickFullMessage(true));
                ctx.progress().finish();
                return result;
            }
            result.noRoom = false;
            goOnWithoutUndoCopy();
        }
    }

    // Before the first change, for every change: a record of what the save
    // did registers here, so a save stopped before it still records what
    // landed (PendingChange::beforeSave).
    // What each format's write session plans for: every change of the
    // save that writes it, whichever asks first (SaveContext::
    // changesWriting()).
    {
        std::map<std::string, int> writing;
        std::map<std::string, int> playlistEdits;
        for (const auto &change : changes) {
            // A playlist edit that writes nothing but playlist tables:
            // one that also writes rows needs the database as any other.
            const bool playlistEdit = !change->playlistEdited().isEmpty() && !change->writesRows();
            for (const QString &format : change->formatsTouched()) {
                ++writing[format.toStdString()];
                if (playlistEdit) {
                    ++playlistEdits[format.toStdString()];
                }
            }
        }
        for (const auto &[format, count] : writing) {
            ctx.setChangesWriting(format, count);
            ctx.setPlaylistEditsOnly(format, count > 0 && playlistEdits[format] == count);
        }
    }
    {
        std::map<QString, QString> last;
        for (const auto &change : changes) {
            if (change->ordersPlaylist()) {
                last[change->playlistEdited()] = change->id();
            }
        }
        QStringList ids;
        for (const auto &[playlist, id] : last) {
            ids << id;
        }
        ctx.setPlaylistOrderers(ids);
    }
    // Named on the label, so a long look at the stick (#424, one read per
    // staged track) does not read as the save standing still.
    if (std::any_of(changes.begin(), changes.end(),
                    [](const auto &change) { return change->looksAtStickBeforeSave(); })) {
        ctx.status(QStringLiteral("Checking what changed on the stick since you chose this"));
    }
    // A look that threw: no change is applied.
    bool stoppedLooking = false;
    for (const auto &change : changes) {
        // Cancelled while the changes look at the stick again (#424, a
        // read per staged track): no change has landed yet, so the loop
        // below lands none, and the rest need not look.
        if (ctx.cancel().cancelled()) {
            break;
        }
        // Nothing has landed yet: a look that throws ends the save as one
        // that wrote nothing, gone back by the same way as a first change
        // that fails (below), not as one stopped nobody knows where.
        try {
            change->beforeSave(ctx);
        } catch (const application::OperationCancelled &) {
            result.cancelled = true;
            stoppedLooking = true;
            break;
        } catch (const std::exception &e) {
            result.failedId = change->id();
            result.error = QString::fromUtf8(e.what());
            if (!ctx.rekordboxPath().isEmpty() || !ctx.enginePath().isEmpty()) {
                ctx.log().record("save: stopped before anything was written, at \"" + change->description().toStdString()
                                 + "\" looking at the stick: " + e.what());
            }
            ctx.markSaveFailed();
            stoppedLooking = true;
            break;
        }
    }
    // The readers those looks shared, closed before anything writes the
    // catalogs they read.
    closeStagedTrackReaders(ctx);
    // export.pdb as it is before the first write, for the record of what
    // this save changed there (#457). After the beforeSave calls: Undo Last
    // Save and the page's own save say in theirs that the record is theirs.
    if (baselineAtStart.exists && !ctx.rekordboxBaselineRecordedBySave() && mayWriteExportPdb && !stoppedLooking) {
        save_activity::stage(QStringLiteral("loop: reading the rekordbox library for the record"));
        readRekordboxBeforeSave(ctx, baselineAtStart);
    }

    std::map<QString, std::string> anotherTrack;
    if (!stoppedLooking && !ctx.cancel().cancelled()) {
        anotherTrack = onAnotherTracksRow(changes, ctx);
    }

    size_t done = 0;
    // The unit keys of every change that landed (not of one left alone,
    // which wrote nothing), and once a cancel has arrived, which of the
    // changes still to come belong to a unit one of them started
    // (changesACancelLetsLand()).
    QStringList landedKeys;
    // The unit keys of a change skipped over a damaged Engine row: the rest
    // of its unit is skipped too.
    QStringList skippedUnitKeys;
    // Those skipped as a row of the unit is another track's now: known
    // before the first write, so nothing of such a unit lands.
    QStringList anotherTrackKeys;
    for (const auto &change : changes) {
        if (anotherTrack.count(change->id())) {
            anotherTrackKeys << change->unitKeys();
        }
    }
    skippedUnitKeys << anotherTrackKeys;
    // Those of them skipped for a damaged row, not for an unknown sample
    // rate (#433), whose note says why.
    QStringList damagedUnitKeys;
    const auto sharesAKey = [](const QStringList &keys, const QStringList &in) {
        return std::any_of(keys.begin(), keys.end(), [&](const QString &key) { return in.contains(key); });
    };
    std::vector<bool> finishesAUnit;
    // Said only if the save's own rollback (below) does not put it right:
    // that one starts from the copies taken before the save, so a stick it
    // put back has nothing left of the change whose put-back failed.
    std::optional<QString> changeUndoError;
    // The changes that share the save's held writes (the export.pdb rows,
    // PendingChange::sharesHeldWrites()) applied since those last landed:
    // whose rows a landing writes, and whose a failed one names.
    std::vector<size_t> holding;
    // Lands the held writes before changes[before], or at the end when
    // there is none. A landing that fails is the failure of the changes
    // whose rows it held, not of the change after it, which never ran: it
    // is reported as theirs (failedId the last of them), and the save goes
    // back whole. Nothing of a change is open then, so no change is rolled
    // back on its own.
    const auto land = [&](std::optional<size_t> before) {
        try {
            ctx.landHeldWrites();
            holding.clear();
            return true;
        } catch (const std::exception &e) {
            QString whose;
            if (!holding.empty()) {
                const auto &last = changes[holding.back()];
                result.failedId = last->id();
                whose = holding.size() == 1
                            ? QStringLiteral("the rows \"%1\" held for export.pdb").arg(last->description())
                            : QStringLiteral("the rows %1 changes held for export.pdb (the last of them \"%2\")")
                                  .arg(holding.size())
                                  .arg(last->description());
            } else {
                whose = QStringLiteral("the rows held for export.pdb");
            }
            result.error = QStringLiteral("%1 were not written: %2").arg(whose, QString::fromStdString(e.what()));
            if (!ctx.rekordboxPath().isEmpty() || !ctx.enginePath().isEmpty()) {
                ctx.log().record("save: stopped "
                                 + (before ? "before \"" + changes[*before]->description().toStdString() + "\""
                                           : std::string("at the end"))
                                 + ": " + result.error.toStdString());
            }
            ctx.markSaveFailed();
            return false;
        }
    };
    // An undo declares nothing: the backup it restores says what it writes.
    if (std::none_of(changes.begin(), changes.end(), [](const auto &change) {
            return dynamic_cast<const RestoreBackupsChange *>(change.get()) != nullptr;
        })) {
        ctx.countedForRoom(mayWrite);
    }
    for (size_t index = 0; index < changes.size() && !stoppedLooking; ++index) {
        const auto &change = changes[index];
        // Between units only: the rest of a unit a cancel arrived inside
        // still lands, wherever it is staged (PendingChange::unitKeys()),
        // and nothing else does.
        // Asked once a change: a cancel may arrive at any moment.
        const bool cancelled = ctx.cancel().cancelled();
        if (cancelled) {
            if (!result.cancelled) {
                result.cancelled = true;
                finishesAUnit = changesACancelLetsLand(landedKeys, changes, index);
            }
        }
        if (const auto other = anotherTrack.find(change->id()); other != anotherTrack.end()) {
            if (cancelled) {
                continue;  // still to do, as the others not reached
            }
            ctx.addSummaryNote(QStringLiteral("Not written: %1. That entry in %2 names another file now. %3")
                                   .arg(change->description(), formatLabel(other->second), chooseAnewAdvice()));
            result.appliedIds << change->id();
            result.skippedIds << change->id();
            result.leftAloneIds << change->id();
            result.changedSinceStagedIds << change->id();
            result.notedIds << change->id();
            ctx.progress().tick(itemsTick(++done));
            continue;
        }
        // The rest of a unit whose change met a damaged Engine row (below)
        // is not applied either: a unit lands whole or not at all. Also
        // after a cancel: still staged without the part that met the row,
        // the next save would write these alone.
        if (sharesAKey(change->unitKeys(), skippedUnitKeys)) {
            const bool damaged = sharesAKey(change->unitKeys(), damagedUnitKeys);
            const bool another = sharesAKey(change->unitKeys(), anotherTrackKeys);
            ctx.log().record("save: skipped \"" + change->description().toStdString()
                             + (another   ? "\": part of the same change as a row that is another track's now"
                                : damaged ? "\": part of the same change as a damaged Engine row"
                                        : "\": part of the same change as an Engine row without a sample rate"));
            ctx.addSummaryNote(QStringLiteral("Not written either, part of the same change: %1")
                                   .arg(change->description()));
            // Never applied, and still to do: as left alone as the change
            // that met the row (below).
            result.appliedIds << change->id();
            result.skippedIds << change->id();
            result.leftAloneIds << change->id();
            if (damaged) {
                result.damagedRowIds << change->id();
            }
            if (another) {
                result.notedIds << change->id();
            }
            ctx.progress().tick(itemsTick(++done));
            continue;
        }
        if (cancelled && !finishesAUnit[index]) {
            continue;
        }
        ctx.status(change->subject());
        // Named before the held writes land: a write that hangs there is this change's wait, not the last one's.
        save_activity::change(index + 1, changes.size(), change->id());
        // What the changes before it hold in memory (the save's one
        // export.pdb buffer) reaches the file before a change that may open
        // the file itself.
        if (!change->sharesHeldWrites() && !land(index)) {
            break;
        }
        ChangeOutcome outcome;
        bool damagedRowSkipped = false;
        try {
            // Every 200th and any slow one: a save holds over a thousand
            // changes, and a CI log is capped (#144).
            QElapsedTimer applyTimer;
            applyTimer.start();
            ctx.beginChange(change->doneByAnEarlierOne() ? std::vector<BackupTarget>{} : declaredByChange[index]);
            ctx.setUnitBegun([&] { return sharesAKey(change->unitKeys(), landedKeys); });
            outcome = change->apply(ctx);
            ctx.setUnitBegun({});
            if (outcome.ok) {
                ctx.stopIfAFlushWasLost();
            }
            if (outcome.ok) {
                ctx.noteChangeMeasured(static_cast<double>(applyTimer.nsecsElapsed()) / 1e9);
            }
            if (index % 200 == 0 || index + 1 == changes.size() || applyTimer.elapsed() > 2000) {
                qCInfo(lcSave) << "loop: applied" << index + 1 << "of" << changes.size() << change->id() << "in"
                               << applyTimer.elapsed() << "ms";
            }
        } catch (const infrastructure::engine::DamagedEngineRowError &e) {
            // One Engine row with a damaged blob (#107): the writer left it
            // alone before writing anything of it, and it is no reason to
            // stop the save. Whatever else this change wrote goes back, so
            // the change is skipped whole, the rest of its unit with it,
            // and the rest of the save lands. Unless part of its unit has
            // landed already: that part cannot be taken back alone, so the
            // save fails and goes back whole, as before. So does a change
            // that shares the held writes: its rows are in the save's one
            // export.pdb buffer with the others', where rolling the change
            // back does not reach them, and the next landing would write
            // them.
            const auto *unknownRate = dynamic_cast<const infrastructure::engine::UnknownEngineRateError *>(&e);
            const QString reason = QString::fromStdString(unknownRate ? unknownRate->reason() : e.what());
            if (sharesAKey(change->unitKeys(), landedKeys)) {
                outcome = ChangeOutcome::failure(
                    reason
                    + QStringLiteral(". Other parts of the same change had been written already, so the save "
                                     "puts everything back."));
            } else if (change->sharesHeldWrites()) {
                outcome = ChangeOutcome::failure(
                    reason
                    + QStringLiteral(". Its rows for export.pdb are held with the rest of the save's and cannot be "
                                     "taken back alone, so the save puts everything back."));
            } else {
                const std::optional<QString> undoError = ctx.rollBackChange(true);
                if (undoError) {
                    // Already rolled back: the failure path below must not
                    // roll back again.
                    damagedRowSkipped = true;
                    outcome = ChangeOutcome::failure(reason + QStringLiteral("; ")
                                                     + *undoError);
                } else {
                    // Left alone, not an ordinary skip: nothing of it is on
                    // the stick (rolled back above) and what it was for is
                    // still to do once the row is whole. A record of what
                    // the save did (RecordRekordboxBaselineChange) keeps it
                    // as not done, so it is offered again. Its reason is the
                    // damaged row (damagedRowIds), which the summary says.
                    outcome = ChangeOutcome::leaveAlone();
                    damagedRowSkipped = true;
                    skippedUnitKeys << change->unitKeys();
                    ctx.log().record("save: skipped \"" + change->description().toStdString() + "\": " + e.what());
                    if (unknownRate) {
                        ctx.addSummaryNote(QString::fromStdString(e.what()) + QLatin1Char('.'));
                    } else {
                        damagedUnitKeys << change->unitKeys();
                        result.damagedRowIds << change->id();
                        ctx.addSummaryNote(QStringLiteral("Not written, the Engine row is damaged: %1")
                                               .arg(QString::fromStdString(e.what())));
                    }
                }
            }
        } catch (const std::exception &e) {
            // Changes before it may have written: not "nothing was changed".
            outcome = ChangeOutcome::failure(isStickFull(e) ? QString::fromStdString(stickFullMessage(false))
                                                            : QString::fromStdString(e.what()));
            if (isStickFull(e)) {
                ctx.log().record(std::string("save: ") + e.what());
            }
        }
        // A OneLibrary write whose read-back could not be made recorded
        // itself on the context while this change applied (#161): the
        // write had committed, so the writer returned normally instead of
        // throwing out of the middle of the change, and the change lands
        // whole. The summary says the check could not be made, in plain
        // words; the technical detail is for the log line only.
        const QStringList writtenUnchecked = ctx.takeOneLibraryWrittenUnchecked();
        if (!writtenUnchecked.isEmpty()) {
            for (const QString &detail : writtenUnchecked) {
                ctx.log().record("save: \"" + change->description().toStdString()
                                 + "\" wrote into Device Library Plus, but the read-back could not be made: "
                                 + detail.toStdString());
            }
            if (outcome.ok) {
                ctx.addSummaryNote(
                    QStringLiteral("Written in Device Library Plus, but could not be read back to check: %1")
                        .arg(change->description()));
            }
        }
        // A cue a OneLibrary write removed while a hot cue bank list held
        // it took its bank links along (#452): said in the summary, the
        // detail in the log. A change that went back took nothing out,
        // the one skipped over a damaged row included (it was rolled back,
        // though its outcome is ok).
        const QStringList bankLinksDropped = ctx.takeOneLibraryBankLinksDropped();
        if (!bankLinksDropped.isEmpty() && outcome.ok && !damagedRowSkipped) {
            for (const QString &detail : bankLinksDropped) {
                ctx.log().record("save: \"" + change->description().toStdString()
                                 + "\" removed a cue from a hot cue bank in Device Library Plus: " + detail.toStdString());
            }
            ctx.addSummaryNote(QStringLiteral("%1: the hot cue banks in Device Library Plus no longer hold %2, removed or "
                                              "moved by this save. Add it to a bank again in rekordbox to keep it there.")
                                   .arg(change->description(), bankLinksDropped.join(QStringLiteral(", "))));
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
            // is the one state a DJ cannot repair from the page.
            // (A change skipped over a damaged row whose put-back failed has
            // been rolled back already; its error is in outcome.error.)
            if (!damagedRowSkipped) {
                changeUndoError = ctx.rollBackChange();
            }
            // And the changes before it go back too: the save lands whole
            // or not at all (SaveContext::rollBackSave(), below, once the
            // finish hooks have closed what they hold).
            ctx.markSaveFailed();
            break;
        }
        if (outcome.cancelled) {
            ctx.endChange(false);
            result.cancelled = true;
            finishesAUnit = changesACancelLetsLand(landedKeys, changes, index + 1);
            continue;
        }
        // A change skipped over a damaged row was rolled back already, which
        // ended it.
        if (!damagedRowSkipped) {
            save_activity::stage(QStringLiteral("loop: ending the change"));
            ctx.endChange(!outcome.skipped && !outcome.leftAlone);
        }
        if (change->sharesHeldWrites()) {
            holding.push_back(index);
        }
        // One left alone wrote nothing. An ordinary skip may have written
        // (AddToPlaylistChange::onlyReordered()), so it counts as landed.
        if (!outcome.leftAlone) {
            landedKeys << change->unitKeys();
        }
        result.appliedIds << change->id();
        if (changeAppliedHookForTesting()) {
            changeAppliedHookForTesting()(change->id(), ctx);
        }
        if (outcome.skipped) {
            result.skippedIds << change->id();
        }
        if (outcome.leftAlone) {
            result.leftAloneIds << change->id();
        }
        if (outcome.skipped && outcome.reason == LeftAloneReason::ChangedSinceStaged) {
            result.changedSinceStagedIds << change->id();
        }
        ctx.progress().tick(itemsTick(++done));
    }
    if (!ctx.saveFailed()) {
        settleAtTheEnd(changes, ctx, result);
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
    // The undo copy that ran alongside the changes, if one did: complete
    // before the held writes land and the commits write the stick. One
    // that failed fails the save, which goes back whole; nothing of the
    // stick's own was written before this.
    save_activity::changesOver();
    save_activity::stage(QStringLiteral("loop: joining the undo copy"));
    try {
        ctx.joinUndoCopy();
    } catch (const std::exception &e) {
        if (result.error.isEmpty()) {
            result.error = QString::fromUtf8(e.what());
        }
        ctx.markSaveFailed();
    }
    ctx.status(QStringLiteral("Committing changes to the stick"));
    ctx.progress().tick(itemsTick(changes.size()));
    // The rows the changes held in memory, written once for the whole
    // save, before anything below reads the stick (the import record, the
    // scratch copies' commit). Not after a failure: the save goes back.
    if (!ctx.saveFailed()) {
        save_activity::stage(QStringLiteral("loop: landing the held writes"));
        (void)land(std::nullopt);
    }
    // Nor after a cancel before the first change: that save writes nothing,
    // this step included, and leaves nothing to undo.
    const bool nothingRun = result.cancelled && result.appliedIds.isEmpty();
    const bool levelImport = importLevelWanted && !nothingRun;
    save_activity::stage(QStringLiteral("loop: keeping the import level"));
    // Nothing into an Engine database another program changed while the save
    // waited (#514): settleImportLevel() says where the two stay apart.
    QString importWarning = ctx.saveFailed()
        ? QString()
        : keepImportLevel(ctx, levelImport && !ctx.changedByOthers(engineDatabase), engineCounted());

    // ok means "the whole batch went through". A cancel hands the hooks
    // false, so a scratch copy commits what completed; a failed save
    // (ctx.saveFailed()) has it commit nothing.
    qCInfo(lcSave) << "loop: finish hooks";
    save_activity::stage(QStringLiteral("loop: finish hooks"));
    const auto finish = ctx.runFinishHooks(result.error.isEmpty() && !result.cancelled);
    qCInfo(lcSave) << "loop: finish hooks done";
    save_activity::stage(QStringLiteral("loop: finish hooks done"));
    if (finish.error) {
        // A commit that did not land: whatever the others committed, and
        // whatever the changes wrote straight onto the stick, goes back
        // with it, or the formats would disagree by exactly that commit.
        ctx.markSaveFailed();
    }
    std::optional<QString> rollbackError;
    bool waitFirst = false;
    if (ctx.saveFailed()) {
        rollbackError = ctx.rollBackSave();
        result.rolledBack = !rollbackError;
        // A change a cancel let land that then failed: nothing the cancel
        // would have kept was kept, so the save reads as the failure it is
        // and not as a cancel (the pages decide on `cancelled` first).
        result.cancelled = false;
        if (rollbackError) {
            result.error.remove(RestoreBackupsChange::KeptNothing);  // not so
            // What to do is said once, at the end.
            waitFirst = result.error.contains(RestoreBackupsChange::TryAgainSoon);
            result.error.remove(RestoreBackupsChange::TryAgainSoon);
            RestoreBackupsChange::removeCloseProgram(result.error);
            while (result.error.endsWith(QLatin1Char('.'))) {
                result.error.chop(1); // one sentence with what follows
            }
        }
        // Not when the save's own rollback, told of below, failed at the same.
        if (changeUndoError && rollbackError && *changeUndoError != *rollbackError && ctx.onlyLeftToOthers().isEmpty()) {
            result.error += QStringLiteral(", and putting back what it had already written failed (%1)")
                                .arg(*changeUndoError);
        }
        result.appliedIds.clear();
        result.skippedIds.clear();
        result.leftAloneIds.clear();
        result.damagedRowIds.clear();
        result.changedSinceStagedIds.clear();
        result.notedIds.clear();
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
    // Another program wrote a library while this save waited (#514): what
    // the save reads back below is not the save's to vouch for.
    bool othersWroteALibrary = false;
    if (!ctx.saveFailed() && !finish.error && result.error.isEmpty()) {
        for (const std::string &file : ctx.recordFiles()) {
            othersWroteALibrary = othersWroteALibrary || (file.ends_with(".db") && ctx.changedByOthers(file));
        }
    }
    if (levelImport && importWarning.isEmpty() && !ctx.saveFailed()) {
        importWarning = settleImportLevel(ctx, !ctx.changedByOthers(engineDatabase));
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
            after.leftAloneIds = result.leftAloneIds;
        }
        after.succeeded = result.error.isEmpty() && !result.cancelled && !ctx.saveFailed();
        for (const auto &change : changes) {
            if (after.appliedIds.contains(change->id()) && !after.skippedIds.contains(change->id())) {
                for (auto &write : change->rekordboxWrites()) {
                    after.rekordboxWrites.push_back(std::move(write));
                }
                for (auto &key : change->itemKeysLeftAlone()) {
                    after.itemKeysLeftAlone.insert(std::move(key));
                }
            }
        }
        // The genres for the record (#368 S3), from the stick as the save
        // left it, never from what it meant to write: after a cancel or a
        // skip too, and nothing after a save that went back. Read only
        // where the record needs them: this save wrote a genre, it is the
        // Sync that writes the record, or the record on the stick was not
        // current (its sequence not export.pdb's) or not in step when the
        // save began. Any other save carries the recorded genres as they
        // are, so a rating opens no library for them. A stick without a
        // record needs none unless this save writes one. Not for Undo,
        // which puts the record and its companion back whole.
        if (!ctx.saveFailed()) {
            std::string stickRoot;
            std::vector<std::string> genresWritten;
            bool writtenKnown = false;  // every change has said what it wrote
            const auto readBackFailed = [&](const std::string &why, bool say = true) {
                // Nothing agreed, every written file asked about rather than
                // restored; changed as far as it is known, and when it is
                // not, the record moves all the same.
                after.genres.agreed.clear();
                after.genres.unknownKeys = writtenGenreKeys(stickRoot, genresWritten);
                // A change that could not say what it wrote may have written
                // any file's genre: every recorded genre is forgotten, none
                // carried as if it still held.
                // After a Sync nothing it did not write is known to hold
                // either: forgetting is the safe side.
                after.genres.forgetAll = !writtenKnown || ctx.rekordboxBaselineRecordedBySave();
                after.genres.changed = after.genres.changed || !genresWritten.empty() || !writtenKnown;
                try {
                    ctx.log().record("save: genres not read back: " + why);
                } catch (const std::exception &) {
                    // the warning below still says it
                }
                if (!say) {
                    return;
                }
                afterCommitWarnings << QStringLiteral("The genres of this save could not be read back (%1). The next "
                                                      "Sync after %2 Export asks about them rather than restores them.")
                                           .arg(QString::fromStdString(why),
                                                productName(domain::product_names::kRekordbox));
            };
            try {
                stickRoot = ctx.stickRoot();
                for (const auto &change : changes) {
                    if (after.appliedIds.contains(change->id()) && !after.skippedIds.contains(change->id())
                        && !after.leftAloneIds.contains(change->id())) {
                        for (auto &file : change->genresWritten()) {
                            genresWritten.push_back(std::move(file));
                        }
                    }
                }
                writtenKnown = true;
                after.genres.changed = !genresWritten.empty();
                std::error_code recordEc;
                const bool recordThere =
                    !stickRoot.empty()
                    && (std::filesystem::exists(infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(stickRoot)),
                                                recordEc)
                        || recordEc);
                const bool undo = std::all_of(changes.begin(), changes.end(), [](const auto &change) {
                    return dynamic_cast<const RestoreBackupsChange *>(change.get()) != nullptr;
                });
                // Without a rekordbox path the sequences are not read, and
                // the record is taken for not current.
                const bool current = baselineAtStart.exists && baselineAtStart.baselineSequence
                    && baselineAtStart.pdbSequence && *baselineAtStart.baselineSequence == *baselineAtStart.pdbSequence;
                const bool sync = ctx.rekordboxBaselineRecordedBySave();
                // Without a rekordbox path no record is written, only g for a
                // genre this save wrote (recordGenresAlone): nothing else
                // needs the libraries, so a rating opens none of them.
                const bool needed = ctx.rekordboxPath().isEmpty()
                    ? !genresWritten.empty() || sync
                    : !genresWritten.empty() || sync || !current || !baselineAtStart.inStep;
                if (!nothingRun && !undo && (recordThere || sync) && needed && othersWroteALibrary) {
                    // Read now, a library holds the other program's work, and
                    // may show it through Seabass's own log: nothing it says
                    // is carried. What happened is said once, below.
                    readBackFailed("another program changed a library during this save", false);
                } else if (!nothingRun && !undo && (recordThere || sync) && needed) {
                    save_activity::stage(QStringLiteral("loop: reading the genres back"));
                    ctx.status(QStringLiteral("Reading the genres back from the stick"));
                    const GenreLibraries libraries = readGenreLibraries(stickRoot, ctx.rekordboxPath().toStdString(),
                                                                        ctx.enginePath().toStdString());
                    after.genres = genresFrom(libraries, genresWritten);
                    // A Sync whose libraries could not all be read back:
                    // every recorded genre forgotten, none carried (#368).
                    after.genres.forgetAll = sync && !libraries.whole();
                    ctx.log().record("save: genres read back: " + std::to_string(after.genres.agreed.size())
                                     + " file(s) every library agrees on, "
                                     + std::to_string(after.genres.unknownKeys.size()) + " forgotten (written and not read back, or not compared)"
                                     + (after.genres.unknownPaths.empty()
                                            ? std::string()
                                            : ", " + std::to_string(after.genres.unknownPaths.size()) + " twin path(s) forgotten")
                                     + (after.genres.changed ? ", genres written" : "")
                                     + (after.genres.forgetAll ? ", every recorded genre forgotten" : "")
                                     + (libraries.error.empty() ? std::string() : " (" + libraries.error + ")"));
                }
            } catch (const std::exception &e) {
                readBackFailed(e.what());
            } catch (...) {
                readBackFailed("an unknown error");
            }
        }
        if (ctx.tagsReader() && !ctx.saveFailed() && !nothingRun && !othersWroteALibrary) {
            try {
                after.tags = ctx.tagsReader()();
            } catch (const std::exception &e) {
                ctx.log().record(std::string("save: My Tags not read back: ") + e.what());
                afterCommitWarnings << QStringLiteral("The My Tags of this save could not be read back (%1). The next "
                                                      "Sync after %2 Export asks about them.")
                                           .arg(QString::fromStdString(e.what()),
                                                productName(domain::product_names::kRekordbox));
            } catch (...) {
                ctx.log().record("save: My Tags not read back");
                afterCommitWarnings << QStringLiteral("The My Tags of this save could not be read back. The next Sync "
                                                      "after %1 Export asks about them.")
                                           .arg(productName(domain::product_names::kRekordbox));
            }
        }
        qCInfo(lcSave) << "loop: after-commit hooks";
        save_activity::stage(QStringLiteral("loop: after-commit hooks"));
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
    // Another program wrote a library while this save waited (#514). The save
    // stands, but that library may not hold all of it, and Seabass's own log
    // must not stay beside the other program's database. After the hooks
    // above, which need what the save shares until its writers close; while
    // they read, the save's own connections are open, so nothing of theirs
    // closing plays the log in. Nothing of the save vouches for that library
    // afterwards (the genres above, the fingerprints below).
    std::vector<std::string> changedByOthers;
    if (!ctx.saveFailed() && !finish.error && result.error.isEmpty()) {
        const SaveContext::ChangedByOthers changed = ctx.setAsideLogsOfLibrariesChangedByOthers();
        changedByOthers = changed.databases;
        if (!changed.databases.empty()) {
            bool plural = false;
            const QString which = namedOnStick(changed.databases, ctx.stickRoot(), &plural);
            // What happened, what else is true of it, and what to do, each
            // once. Nothing sends the person to Library Health: it does not
            // look for a damaged database.
            const bool maybe = ctx.onlyMayHaveChanged(changed.databases);
            QString warning = (maybe ? QStringLiteral("Another program had %1 open during this save and may have changed "
                                                      "%2, so some of these changes may be missing there.")
                                           .arg(which, plural ? QStringLiteral("them") : QStringLiteral("it"))
                                     : QStringLiteral("Another program changed %1 during this save, so some of these "
                                                      "changes may be missing there.")
                                           .arg(which));
            const QString close = QStringLiteral("Close %1 and %2").arg(productName(domain::product_names::kRekordbox),
                                                                        productName(domain::product_names::kEngineDj));
            // Where a log both wrote stays, rows are in it a player does not
            // read until rekordbox folds them: said first, as opening the
            // stick in rekordbox comes before closing it.
            if (const QString shared = ctx.sharedLogsBesideOthers(); !shared.isEmpty()) {
                warning += QStringLiteral(" The change log beside %1 holds what both programs wrote, and a player does "
                                          "not read it. Open the stick once in %2 before you play from it.")
                               .arg(shared, productName(domain::product_names::kRekordbox));
            }
            const QString facts = besideOthersSaid(ctx, false, maybe);
            if (facts.isEmpty()) {
                warning += QStringLiteral(" %1 before you save again. Undo Last Save brings back %2 from before this "
                                          "save, but also removes %3 the other program wrote.")
                               .arg(close, plural ? QStringLiteral("the libraries") : QStringLiteral("the library"),
                                    maybe ? QStringLiteral("anything") : QStringLiteral("what"));
            } else {
                warning += QStringLiteral(" %1.").arg(close) + facts;
            }
            result.warning = result.warning.isEmpty() ? warning : result.warning + QStringLiteral("; ") + warning;
            if (!changed.setAside.empty()) {
                QStringList names;
                for (const std::string &file : changed.setAside) {
                    names << QString::fromStdString(pathToUtf8(pathFromUtf8(file).filename()));
                }
                ctx.addSummaryNote(QStringLiteral("Seabass kept its own change log of %1 aside as %2, so that nothing "
                                                  "plays it into %3.")
                                       .arg(which, names.join(QStringLiteral(", ")),
                                            maybe ? QStringLiteral("a library another program may have changed")
                                                  : QStringLiteral("what the other program wrote")));
            }
        }
    }
    // Last, after every backup of this save, its hooks' own included.
    logRecordInStep(ctx, baselineAtStart, !rollbackError, nothingRun);
    // Everything this save left for the kernel to write later (the backup
    // archive, the log) is written now, while the dialog still says the
    // stick is being committed, and not at eject. Also before anything below
    // discards or releases records: what a rollback or an undo removed and
    // moved is on the stick before the backup that could put it right goes
    // (#523). See flushFilesystemOf().
    if (const std::string stick = ctx.stickRoot(); !stick.empty()) {
        infrastructure::flushFilesystemOf(stick);
    }
    // The changes went through, and the stick went before the save's last step
    // (#619): the hooks above, their records and the flush did not all reach
    // it. No flush counts as lost then, as there was nothing to flush. One
    // that failed says itself what became of it.
    const auto wentBeforeTheEnd = [&] {
        return !nothingRun && !ctx.saveFailed() && !finish.error && result.error.isEmpty() && ctx.stickWentBeforeTheEnd();
    };
    // Nobody knows then what the stick holds of this save, or of what put it
    // back. The one place it is said.
    const bool inDoubt = wentBeforeTheEnd() || ctx.aFlushWasLost();
    if (inDoubt) {
        const QString said = QString::fromUtf8(StickDidNotTakeIt::NotTaken);
        const QString why = QString::fromStdString(ctx.notTakenText());
        ctx.log().record("save: " + why.toStdString());
        if (ctx.saveFailed()) {
            if (!result.error.contains(said) && !(finish.error && finish.error->contains(said))) {
                afterCommitWarnings << why;
            }
        } else {
            afterCommitWarnings << lostFlushText(ctx, changes, false, ctx.hasBackups());
        }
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
    if (finish.error && result.error.isEmpty()) {
        // Whatever the hooks were committing did not land. Every change is
        // still pending: the lists were emptied where the save was taken
        // back (markSaveFailed() above).
        result.error = *finish.error;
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
            // on the stick keeps Undo Last Save on offer. After a failed save
            // its changes are still staged, and Undo Last Save does nothing
            // while they are: the button is then Discard and Undo Last Save
            // (EditSessionHost). After a failed undo nothing is staged, and it
            // is the save before that is taken back. Where Carry On put a save
            // back, the session says what to press.
            const auto *undo = changes.empty() ? nullptr : dynamic_cast<const RestoreBackupsChange *>(changes.front().get());
            // Rare: the log stayed held, or the stick refused the move.
            bool besidePlural = false;
            bool maybePlural = false;
            const QString beside = ctx.olderLogsBeside(&besidePlural);
            const QString maybeBeside = ctx.maybeOlderLogsBeside(&maybePlural);
            const QString besideOthers = besideOthersSaid(ctx, true);
            // Both, the sure one first; a library is in one of them at most
            // (#523). The way out comes once, after them.
            QStringList olderLogs;
            if (!beside.isEmpty()) {
                olderLogs << (besidePlural ? QStringLiteral("Seabass could not move its own logs away from %1, so the next "
                                                            "program that opens them may call them damaged")
                                           : QStringLiteral("Seabass could not move its own log away from %1, so the next "
                                                            "program that opens it may call it damaged"))
                                 .arg(beside);
            }
            if (!maybeBeside.isEmpty()) {
                olderLogs << (maybePlural ? QStringLiteral("The logs beside %1 may be older ones, so the next program that "
                                                           "opens them may call them damaged")
                                          : QStringLiteral("The log beside %1 may be an older one, so the next program that "
                                                           "opens it may call it damaged"))
                                 .arg(maybeBeside);
            }
            const QString olderLog = olderLogs.join(QStringLiteral(". "));
            if (const QString left = ctx.onlyLeftToOthers(); !left.isEmpty()) {
                // An undo stopped by that has said it just now.
                result.error += result.error.contains(left + QStringLiteral(" could not be put back: another program changed it"))
                        || result.error.contains(left + QStringLiteral(" could not be removed: another program changed it"))
                    ? QStringLiteral("; Seabass left that as it is now. ")
                    : (ctx.othersOnlyMayHaveChanged()
                           ? QStringLiteral("; another program had %1 open and may have changed it, so Seabass left that as it is now. ")
                           : QStringLiteral("; another program changed %1 while Seabass waited, so Seabass left that as it is now. "))
                          .arg(left);
                result.error += QStringLiteral("The other library files are back as they were before %1, so the "
                                               "libraries on the stick may not match each other. ")
                                    .arg(undo ? QStringLiteral("this undo") : QStringLiteral("this save"));
                if (!olderLog.isEmpty()) {
                    result.error += olderLog + QStringLiteral(". ");
                }
                // What the closing writers may have left in that library,
                // or beside it (#514).
                if (!besideOthers.isEmpty()) {
                    result.error += besideOthers.mid(1) + QLatin1Char(' ');
                }
                if (!undo) {
                    result.error += QStringLiteral("To put them all back as they were before this save, close the other "
                                                   "program, then press Discard and Undo Last Save. It discards your "
                                                   "changes and restores this save's backup, which can replace what the "
                                                   "other program wrote");
                    if (!besideOthers.isEmpty()) {
                        result.error += QStringLiteral(". Don't save again before that");
                    }
                } else if (undo->isCarryOnsPutBack()) {
                    result.error += QStringLiteral("Close the other program first");
                } else {
                    result.error += QStringLiteral("To take back the last save after all, close the other program, then "
                                                   "press Undo Last Save again. It restores the backup made before that "
                                                   "save, which can replace what the other program wrote");
                }
            } else {
                // Why, unless what stopped it has said just that.
                const QString why = result.error.contains(*rollbackError) ? QString()
                                                                          : QStringLiteral(" (%1)").arg(*rollbackError);
                result.error += QStringLiteral("; putting the stick back as it was before %2 failed%1")
                                    .arg(why, undo ? QStringLiteral("this undo") : QStringLiteral("this save"));
                if (const QString stayed = ctx.notPutBack(); !stayed.isEmpty()) {
                    // Which is in which state (#470).
                    result.error += QStringLiteral(". %1 may still hold what %2 wrote; the other library files are as they "
                                                   "were before it%3")
                                        .arg(stayed.left(1).toUpper() + stayed.mid(1),
                                             undo ? QStringLiteral("this undo") : QStringLiteral("this save"),
                                             undo ? QString() : QStringLiteral(". The backup is kept"));
                }
                if (!olderLog.isEmpty()) {
                    result.error += QStringLiteral(". ") + olderLog;
                }
                if (!besideOthers.isEmpty()) {
                    result.error += QLatin1Char('.') + besideOthers.chopped(1);
                }
                // First what stopped it (#492). What that program saves to
                // the stick from here on, the undo would take back.
                const QString toDo = ctx.putBackHeldOpen()
                    ? QStringLiteral("close the other program without saving to the stick with it, ")
                    : waitFirst
                    ? QStringLiteral("wait a few seconds, make sure that the stick is plugged in, ")
                    : QStringLiteral("make sure that the stick is plugged in and has some room free, ");
                if (!undo) {
                    // Saved again first, the undo would go back only to what
                    // this save left, where the stick has no Carry On.
                    result.error += QStringLiteral(". To put it back, %1then press Discard and Undo Last Save. It "
                                                   "discards your changes and restores this save's backup. Don't save "
                                                   "again before that")
                                        .arg(toDo);
                } else if (!undo->isCarryOnsPutBack()) {
                    result.error += QStringLiteral(". %1then press Undo Last Save again. It restores the backup made "
                                                   "before that save")
                                        .arg(toDo.left(1).toUpper() + toDo.mid(1));
                }
            }
            result.error += QLatin1Char('.');
        } else if (inDoubt) {
            // Everything went back as far as this computer knows. The stick
            // may hold something else: the records stay, and the note that
            // names them.
            ctx.log().record("save: its backup, where it made one, is kept: the stick may not hold what was put back");
            if (const QString toDo = afterLostFlush(ctx, changes, true, ctx.hasBackups()); !toDo.isEmpty() && !result.error.contains(toDo)) {
                result.error += (result.error.endsWith(QLatin1Char('.')) ? QStringLiteral(" ") : QStringLiteral(". ")) + toDo
                    + QLatin1Char('.');
            }
        } else {
            // Everything went back, so the records this save took are
            // copies of a stick that never changed. Round 5 found one left
            // on a stick too full to save to: a complete record, taking
            // the space the save had just been refused for.
            ctx.discardBackupsTakenThisSave();
            ctx.noteAsBeforeSave();
            result.error = withWhatToDoForTheNote(result.error);
        }
        bool plural = false;
        if (QString theirs = ctx.leftInPlace(&plural); !theirs.isEmpty()) {
            theirs[0] = theirs[0].toUpper();
            result.error += result.error.endsWith(QLatin1Char('.')) ? QStringLiteral(" ") : QStringLiteral(". ");
            // Mostly another program's; a song the stick damaged as it was
            // pulled is told the same.
            result.error += (plural ? QStringLiteral("%1 are not the copies Seabass made, so Seabass left them as they "
                                                     "are. Another program may have put them there.")
                                    : QStringLiteral("%1 is not the copy Seabass made, so Seabass left it as it is. "
                                                     "Another program may have put it there."))
                                .arg(theirs);
            // Where something else is to be done first, that is said above.
            if (!rollbackError && !inDoubt && !dynamic_cast<const RestoreBackupsChange *>(changes.front().get())) {
                result.error += (plural ? QStringLiteral(" To save your changes, move them somewhere else or rename them, "
                                                         "then press Save again.")
                                        : QStringLiteral(" To save your changes, move it somewhere else or rename it, then "
                                                         "press Save again."));
            }
        }
    } else if (nothingRun && !inDoubt) {
        // Nothing was written: its undo copy is of no use to anybody.
        ctx.discardBackupsTakenThisSave();
        ctx.noteAsBeforeSave();
    }
    // Only after the whole batch went through, and only if the stick is
    // actually tight. On a failure or a cancel the backups are the thing
    // that saves you, so nothing is released then; and while there is
    // room, a backup is worth far more than the space it takes.
    //
    // Deliberately not reported as a step or an error: this is Seabass
    // tidying up after itself, and a save that succeeded must not look
    // like it half-failed because a cleanup could not get the lock.
    //
    // Nor when the stick did not take everything: an old backup may be the
    // last that is whole there.
    if (result.error.isEmpty() && !result.cancelled && !inDoubt) {
        result.bytesReleased = ctx.releaseAutomaticBackupsIfTight();
    }
    result.undoRecordsGone = ctx.undoRefusal() == SaveContext::UndoRefusal::RecordsGone;
    result.undoStickGone = ctx.undoRefusal() == SaveContext::UndoRefusal::StickGone;
    result.undoStickFull = ctx.undoRefusal() == SaveContext::UndoRefusal::StickFull;
    result.undoOtherLibrary = ctx.undoRefusal() == SaveContext::UndoRefusal::OtherLibrary;
    result.undoNewerWork = ctx.undoRefusal() == SaveContext::UndoRefusal::NewerWork;
    if (ctx.undoRefusal() == SaveContext::UndoRefusal::AskFirst) {
        result.undoAsk = ctx.undoAsk();
    }

    if (!ctx.saveFailed() && !finish.error) {
        result.notes = ctx.summaryNotes();
        result.info = ctx.summaryInfo();
        result.infoClauses = ctx.summaryInfoClauses();
    }
    ctx.progress().tick(total);
    ctx.progress().finish();
    ctx.closeWriters();
    result.unfinished = !result.error.isEmpty() && ctx.noteStands();
    result.inDoubt = inDoubt;
    result.backups = ctx.takeBackups();
    result.carryOnStamps = ctx.carryOnStamps();
    // Still under the save's lock: what the files its undo would replace
    // hold now, so the undo can tell work written on the stick since
    // (#413). Only for a save that went through, or was cancelled between
    // whole changes: one that failed leaves its files as nobody can vouch
    // for.
    // The files from memory, never from the records on the stick.
    result.recordFiles = ctx.recordFiles();
    result.putBackTimes = ctx.putBackTimes();
    result.changedBeforeWriting = ctx.changedBeforeWriting();
    // A library another program wrote during the save is not the save's to
    // vouch for (#514): Undo Last Save asks before it puts its backup back
    // over that program's work.
    for (const std::string &database : changedByOthers) {
        for (const char *suffix : {"", "-wal", "-journal"}) {
            result.changedDuringSave.insert(application::normalizedPathKey(database + suffix));
        }
    }
    // Nor is a file another program put where a song of this save was to go
    // and did not (left out, cancelled): asked about too, not removed (#583).
    // Nor one it was to write and found to be another's (#625).
    for (const std::string &file : result.recordFiles) {
        if (ctx.holdsAnothersFile(file) || ctx.wasFoundAnothers(file)) {
            result.changedDuringSave.insert(application::normalizedPathKey(file));
        }
    }
    result.unknownBeforeWriting = ctx.unknownBeforeWriting();
    result.cutOffWrites = ctx.cutOffWrites();
    if (ctx.keepsWrittenTimes()) {
        result.writtenTimes = ctx.writtenTimes();
    }
    if (result.error.isEmpty()) {
        QElapsedTimer fingerprinting;
        fingerprinting.start();
        const std::uint64_t readBefore = infrastructure::undoFingerprintBytesRead();
        if (!result.recordFiles.empty()) {
            ctx.status(QStringLiteral("Noting what the save wrote, for Undo Last Save"));
        }
        result.afterFingerprints = afterFingerprintsOf(result.recordFiles, ctx);
        // What it cost, in the stick's log: a database written in place
        // is read back, whole in WAL mode.
        ctx.log().record("undo: " + std::to_string(result.afterFingerprints.size()) + " file(s) fingerprinted in "
                         + std::to_string(fingerprinting.elapsed()) + " ms, "
                         + std::to_string(infrastructure::undoFingerprintBytesRead() - readBefore)
                         + " bytes read back");
    }
    // Once more, last, after the save's own last write to the stick (the line
    // above): what its connections wrote as they closed, the records
    // released or discarded, the log's last lines. Little is left to write
    // by now (#523).
    if (const std::string stick = ctx.stickRoot(); !stick.empty()) {
        ctx.status(QStringLiteral("Committing changes to the stick"));
        infrastructure::flushFilesystemOf(stick);
    }
    // Lost only here (#542), or pulled since (#619). Nothing into the stick's
    // log any more.
    if (!inDoubt && (wentBeforeTheEnd() || ctx.aFlushWasLost())) {
        result.undoneInDoubt = ctx.undoRecordsReleased();
        result.inDoubt = !result.undoneInDoubt;
        if (result.error.isEmpty()) {
            const QString said = lostFlushText(ctx, changes, false, !result.backups.empty());
            result.warning = result.warning.isEmpty() ? said : result.warning + QStringLiteral("; ") + said;
        } else {
            // One that left something behind has said what to do about it.
            result.error += (result.error.endsWith(QLatin1Char('.')) ? QStringLiteral(" ") : QStringLiteral(". "))
                + (result.unfinished ? QString::fromStdString(ctx.notTakenText()) + QLatin1Char('.')
                                     : lostFlushText(ctx, changes, true, false));
        }
    }
    return result;
}

}  // namespace seabass::gui
