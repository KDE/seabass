// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// Closing the window while a full stick backup or a restore runs (#342),
// or a long save in the background: Sync, Sync after rekordbox export,
// beat grids and waveforms (#371). For those, Stop and close stops the
// save after the item in hand; what it wrote is kept, and the rest it did
// not write is dropped on the way out without asking again.
// The job goes on when its page is left, so the window asks, with three
// answers, and no process keeps running hidden after the window:
// - Close when done: the window closes by itself once the job has ended
//   (and asks about unsaved changes then, as ever).
// - Stop and close: the job stops; a backup keeps what it copied, a
//   restore keeps the files it finished. "Stopping..." shows until it
//   has, then the window closes.
// - Keep working: nothing changes, and an earlier Close when done, or
//   Save on quit, is forgotten: Seabass stays open.
// A cancelled backup whose keep or discard question is still open on its
// page is asked about too; both closing answers keep what it copied.
// A cancelled backup's copied part that cannot be kept on the way out is
// left to the archive's journal recovery; the window says so in one line
// for a moment, and closes all the same.
Item {
    id: guard
    // The jobs (StickJobs); a test hands in its own.
    property var jobs: StickJobs
    // The long saves running in the background (EditSessionRegistry
    // .longBackgroundSaves); a test hands in its own.
    property var saves: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry.longBackgroundSaves : []
    property var registry: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry : null
    // Not one that only waits to put the stick back (#271): nothing is left
    // to stop, and the window may close (Main.qml).
    readonly property var savesNow: (guard.saves || []).filter(s => s !== null && s.writing === true
        && s.waitingToPutBack !== true)
    readonly property bool savesRunning: guard.savesNow.length > 0
    readonly property bool stickJobsRunning: guard.jobs !== null && guard.jobs.running === true
    // The saves Stop and close stopped: what they did not write goes once
    // they have ended.
    property var stoppedSaves: []
    property bool closeWhenEnded: false
    signal closeRequested()

    readonly property bool jobsRunning: guard.stickJobsRunning || guard.savesRunning
    readonly property var firstSave: guard.savesRunning ? guard.savesNow[0] : null
    readonly property string kind: guard.stickJobsRunning ? (guard.jobs.runningKind || "")
        : guard.firstSave !== null ? (guard.firstSave.backgroundSaveTag || "save") : ""
    readonly property bool saving: !guard.stickJobsRunning && guard.firstSave !== null
    // The saves the headline does not name: every save beside a backup or
    // restore, every save after the first. Named in the details, with what
    // Stop and close does to them.
    readonly property var otherSaves: guard.stickJobsRunning ? guard.savesNow : guard.savesNow.slice(1)
    // What Stop and close does to the job the headline names.
    readonly property string baseDetail: guard.saving
        ? "Stop and close stops after the item in hand. What was saved is kept; the changes not written yet are "
          + "dropped."
        : guard.restoring
        ? "Stop and close stops after the file in hand. The files already restored are complete; restore "
          + "again later to finish."
        : guard.kind === "pending"
        ? "Close when done and Stop and close both keep what was copied so far, and the next backup goes on "
          + "from there."
        : guard.kind === "decide"
        ? "The keep or discard that was chosen finishes first, either way; then the window can close."
        : "Stop and close keeps what was copied so far, and the next backup goes on from there."
    readonly property string alsoText: {
        const others = guard.otherSaves;
        if (others.length === 0 || guard.registry === null) {
            return "";
        }
        const one = others.length === 1;
        return others.map(s => "Seabass is also " + guard.registry.backgroundSaveDoingText(s.backgroundSaveTag || "")
                          + " " + ((s.stickLabel || "").length > 0 ? "USB Stick " + s.stickLabel : "the stick") + ".")
            .join(" ")
            + " Stop and close stops " + (one ? "that save" : "those saves") + " too, after the item in hand; what "
            + (one ? "it" : "they") + " did not write is dropped. Close when done waits for " + (one ? "it" : "them")
            + " too.";
    }
    // Save on quit waits for one of these saves (#371): for which, and
    // what follows.
    readonly property string waitText: guard.registry !== null ? (guard.registry.saveAllWaitText || "") : ""
    readonly property string keepText: guard.waitText.length > 0
        ? "Keep working leaves what is not saved yet staged, and Seabass stays open." : ""
    // What ran when Stop and close was pressed, for the line while it stops.
    property string stoppedKind: ""
    readonly property string name: guard.saving
        ? ((guard.firstSave.stickLabel || "").length > 0 ? "USB Stick " + guard.firstSave.stickLabel : "")
        : guard.jobs !== null && (guard.jobs.runningName || "").length > 0 ? guard.jobs.runningName : "a USB stick"
    readonly property bool restoring: guard.kind === "restore"

    // Asked by the window's close handling: true when a job runs and the
    // window must stay open for now.
    function ask() {
        // A backup that began or stopped in this same turn counts too: the
        // close must not go by without a question, nor ask the wrong one.
        if (guard.jobs !== null && typeof guard.jobs.tellChanges === "function") {
            guard.jobs.tellChanges();
        }
        if (!guard.jobsRunning) {
            return false;
        }
        if ((guard.stickJobsRunning && guard.jobs.stopping === true) || stoppingDialog.opened) {
            guard.closeWhenEnded = true;
            stoppingDialog.open();
            return true;
        }
        if (!askDialog.opened) {
            askDialog.open();
        }
        return true;
    }

    function headlineText() {
        if (guard.saving) {
            return guard.registry !== null ? guard.registry.backgroundSaveCloseQuestion(guard.kind, guard.name) : "";
        }
        switch (guard.kind) {
        case "restore":
            return "Seabass is restoring a backup to " + guard.name + ". Close the window when the restore is "
                + "done, or stop it now?";
        case "verify":
            return "Seabass is checking the backup of " + guard.name + ". Close the window when that is done, "
                + "or stop it now?";
        case "pending":
            return "The backup of " + guard.name + " was cancelled and asks whether to keep what it copied. "
                + "Close the window and keep it, or keep working?";
        case "decide":
            return "Seabass is finishing the cancelled backup of " + guard.name + ". Close the window when that is "
                + "done, or stop it now?";
        case "compact":
            return "Seabass is compacting the backup of " + guard.name + ". Close the window when that is done, "
                + "or stop it now?";
        default:
            return "Seabass is backing up " + guard.name + ". Close the window when the backup is done, or "
                + "stop it now?";
        }
    }

    MessageDialog {
        id: askDialog
        objectName: "stickJobCloseDialog"
        severity: SeabassDialog.Question
        title: guard.saving ? "A save is running"
            : guard.restoring ? "A restore is running"
            : guard.kind === "pending" ? "A backup waits for an answer" : "A backup is running"
        headline: guard.headlineText()
        detailText: [guard.waitText, guard.baseDetail, guard.alsoText, guard.keepText].filter(t => t.length > 0).join(" ")
        acceptText: "Close when done"
        acceptObjectName: "closeWhenDoneButton"
        alternateText: "Stop and close"
        alternateObjectName: "stopAndCloseButton"
        rejectText: "Keep working"
        rejectObjectName: "keepWorkingButton"
        onAccepted: {
            guard.closeWhenEnded = true;
            // A backup cancelled on its page meanwhile keeps what it
            // copied, as the line above promises: no keep or discard is
            // asked under a window that closes.
            guard.jobs.closeWhenDone = true;
            guard.closeIfEnded();
        }
        onRejected: {
            guard.closeWhenEnded = false;
            guard.jobs.closeWhenDone = false;
            if (guard.registry !== null) {
                guard.registry.quitAfterSave = false;
            }
        }
        onAlternateRequested: {
            guard.closeWhenEnded = true;
            guard.stoppedKind = guard.kind;
            for (const save of guard.savesNow) {
                save.cancelWrite();
            }
            guard.stoppedSaves = guard.stoppedSaves.concat(guard.savesNow);
            if (guard.stickJobsRunning) {
                guard.jobs.stopAll();
            }
            stoppingDialog.open();
            guard.closeIfEnded();
        }
    }

    // Nothing to answer: the window closes by itself when the job has
    // stopped.
    SeabassDialog {
        id: stoppingDialog
        objectName: "stickJobStoppingDialog"
        severity: SeabassDialog.Info
        closePolicy: Popup.NoAutoClose
        title: guard.notice.length > 0 ? "Backup stopped" : "Stopping"
        headline: guard.notice.length > 0 ? guard.notice : "Stopping..."
        detailText: guard.notice.length > 0 ? "The window closes in a moment."
            : guard.stoppedKind.length > 0 && guard.registry !== null
              && guard.registry.backgroundSavePage(guard.stoppedKind).length > 0
            ? "What was saved is kept. The window closes by itself once the item in hand is done."
            : guard.restoring
            ? "The window closes by itself once the file in hand is done."
            : guard.stoppedKind === "decide"
            ? "The keep or discard that was chosen finishes first. The window closes by itself once it is done."
            : "What was copied is kept. The window closes by itself once the backup has stopped."
        // The window is not closing after all: no close a moment later.
        onClosed: noticeTimer.stop()
    }

    // What could not be done on the way out (StickJobs.closeNotice), said
    // for a moment before the window goes; the close is not held for it.
    readonly property string notice: guard.jobs !== null ? (guard.jobs.closeNotice || "") : ""
    property int noticeMs: 4000
    Timer {
        id: noticeTimer
        interval: guard.noticeMs
        onTriggered: {
            stoppingDialog.close();
            guard.closeRequested();
        }
    }

    function closeIfEnded() {
        if (guard.jobsRunning) {
            return;
        }
        const close = guard.closeWhenEnded;
        guard.closeWhenEnded = false;
        // What a stopped save did not write goes, as promised, only when
        // the window closes.
        if (close) {
            for (const save of guard.stoppedSaves) {
                if (save !== null && save.dirty === true) {
                    save.discard();
                }
            }
        }
        guard.stoppedSaves = [];
        guard.jobs.closeWhenDone = false;
        askDialog.close();
        if (close && guard.notice.length > 0) {
            stoppingDialog.open();
            noticeTimer.restart();
            return;
        }
        stoppingDialog.close();
        // Save on quit has sticks left to save: it closes the window.
        const saving = guard.registry !== null && guard.registry.quitAfterSave && guard.registry.savingAll;
        if (close && !saving) {
            guard.closeRequested();
        }
    }
    onJobsRunningChanged: {
        // A job runs again (a Remove Lock retry of the keep) while the
        // line is shown: the window stays, and the person is back in
        // charge of closing it.
        if (guard.jobsRunning && noticeTimer.running) {
            noticeTimer.stop();
            stoppingDialog.close();
        }
        // Not inside the end of a save itself (setWriting(false) tells
        // this before the save has said how it ended and let go of the
        // stick): one turn later. A backup or restore alone, at once.
        if (guard.stoppedSaves.length > 0 || (guard.saves || []).length > 0) {
            Qt.callLater(guard.closeIfEnded);
        } else {
            guard.closeIfEnded();
        }
    }
}
