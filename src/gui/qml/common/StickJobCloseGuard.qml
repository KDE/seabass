// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// Closing the window while a full stick backup or a restore runs (#342).
// The job goes on when its page is left, so the window asks, with three
// answers, and no process keeps running hidden after the window:
// - Close when done: the window closes by itself once the job has ended
//   (and asks about unsaved changes then, as ever).
// - Stop and close: the job stops; a backup keeps what it copied, a
//   restore keeps the files it finished. "Stopping..." shows until it
//   has, then the window closes.
// - Keep working: nothing changes, and an earlier Close when done is
//   forgotten.
Item {
    id: guard
    // The jobs (StickJobs); a test hands in its own.
    property var jobs: StickJobs
    property bool closeWhenEnded: false
    signal closeRequested()

    readonly property bool jobsRunning: guard.jobs !== null && guard.jobs.running === true
    readonly property string kind: guard.jobs !== null ? (guard.jobs.runningKind || "") : ""
    readonly property string name: guard.jobs !== null && (guard.jobs.runningName || "").length > 0
        ? guard.jobs.runningName : "a USB stick"
    readonly property bool restoring: guard.kind === "restore"

    // Asked by the window's close handling: true when a job runs and the
    // window must stay open for now.
    function ask() {
        if (!guard.jobsRunning) {
            return false;
        }
        if (guard.jobs.stopping === true || stoppingDialog.opened) {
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
        switch (guard.kind) {
        case "restore":
            return "Seabass is restoring a backup to " + guard.name + ". Close the window when the restore is "
                + "done, or stop it now?";
        case "verify":
            return "Seabass is checking the backup of " + guard.name + ". Close the window when that is done, "
                + "or stop it now?";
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
        title: guard.restoring ? "A restore is running" : "A backup is running"
        headline: guard.headlineText()
        detailText: guard.restoring
            ? "Stop and close stops after the file in hand. The files already restored are complete; restore "
              + "again later to finish."
            : "Stop and close keeps what was copied so far, and the next backup goes on from there."
        acceptText: "Close when done"
        acceptObjectName: "closeWhenDoneButton"
        alternateText: "Stop and close"
        alternateObjectName: "stopAndCloseButton"
        rejectText: "Keep working"
        rejectObjectName: "keepWorkingButton"
        onAccepted: {
            guard.closeWhenEnded = true;
            guard.closeIfEnded();
        }
        onRejected: guard.closeWhenEnded = false
        onAlternateRequested: {
            guard.closeWhenEnded = true;
            guard.jobs.stopAll();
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
        title: "Stopping"
        headline: "Stopping..."
        detailText: guard.restoring
            ? "The window closes by itself once the file in hand is done."
            : "What was copied is kept. The window closes by itself once the backup has stopped."
    }

    function closeIfEnded() {
        if (guard.jobsRunning) {
            return;
        }
        const close = guard.closeWhenEnded;
        guard.closeWhenEnded = false;
        stoppingDialog.close();
        askDialog.close();
        if (close) {
            guard.closeRequested();
        }
    }
    onJobsRunningChanged: guard.closeIfEnded()
}
