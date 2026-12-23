// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import SeabassGui

// Work that goes on at the foot of the window, on whatever page is open,
// for a page that may be gone. Each row is the analyzer's PassiveProgress
// (one look, #342): a strip that opens into a panel.
// - A save in the background: Clean Up Duplicates (#387), Sync, Sync after
//   rekordbox export and beat grids (#371). What it is doing, in the words
//   of one table (EditSessionRegistry.backgroundSaveSummary), how far it
//   is, and the Cancel that stops it after the item being written, on the
//   strip's own line. The refusals that say "press Cancel on the bar at the
//   bottom of the window" point here.
// - How such a long save ended (EditSessionRegistry.backgroundResults, not
//   a clean-up, which has its own report): one line with what happened,
//   why and what next, until Close. Show details for a save with skips or
//   notes; Open the page and Discard the rest for one that left changes
//   staged (cancelled, failed or its stick pulled).
// - A full stick backup or restore (StickJobs, #342): it opens as a panel
//   with its steps, the file in hand and Cancel; a cancelled backup asks
//   keep or discard here; and how it ended stays as one line with what to
//   do next until Close. Not while its own page is in front: that page
//   shows all of it itself.
ColumnLayout {
    id: root
    // EditSessionRegistry.backgroundSaves: the sessions saving this way.
    property var saves: []
    // EditSessionRegistry.backgroundResults: how the long saves ended.
    property var results: []
    // The registry the words come from; a test may hand in its own.
    property var registry: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry : null
    // A line's "Open <page>": that page on that stick (Main.qml).
    signal openSaveRequested(var result)
    // A line's "Discard the rest".
    signal discardRestRequested(var result)
    // A line's "Show details": its summary.
    signal detailsRequested(var result)
    // A line's Close.
    signal dismissResultRequested(var result)
    // StickJobs.items: the window's backups and restores.
    property var jobs: []
    // The controller of the backup or restore page in front, if one is.
    property var frontController: null
    // A job's title or its "Open" button: its page, with the live
    // controller (a StickJobItem).
    signal openJobRequested(var job)
    // "Show in Folder" of a finished backup.
    signal showFolderRequested(var job)

    spacing: 0
    visible: saveRows.count > 0 || resultRows.count > 0 || root.jobRowsShown > 0
    // How many job rows show now (each counts itself in and out).
    property int jobRowsShown: 0

    Repeater {
        id: saveRows
        model: root.saves
        PassiveProgress {
            id: row
            required property var modelData
            objectName: "backgroundSaveRow"
            Layout.fillWidth: true
            readonly property bool stopping: row.modelData.cancelRequested === true
            readonly property bool puttingBack: row.modelData.waitingToPutBack === true
            readonly property string tag: row.modelData.backgroundSaveTag ?? ""
            readonly property string stickName: row.modelData.stickLabel.length > 0
                ? "USB Stick " + row.modelData.stickLabel : ""
            // What the save waits for, in its own words (the stick pulled
            // and waited for, #229; another program's open file, #271).
            readonly property string notice: row.modelData.writeNotice ?? ""
            // The stick went (#371): said at once, also before the save
            // has its own words for it, never "Do not remove the stick".
            // Once the save writes, a pull cuts it off: no carrying on.
            readonly property bool gone: row.modelData.stickPresent === false
            readonly property bool cutOff: row.gone && row.modelData.writeStarted === true
            running: true
            summary: root.registry === null ? row.notice
                : row.cutOff ? root.registry.backgroundSaveGone(row.tag, row.stickName, true)
                : row.notice.length > 0 ? row.notice
                : row.gone ? root.registry.backgroundSaveGone(row.tag, row.stickName, false)
                : root.registry.backgroundSaveSummary(row.tag, row.stickName)
            done: row.modelData.writeCurrent
            total: row.modelData.writeTotal
            hasDetail: false
            // Its Cancel is on the strip's line, open or closed.
            cancellable: false
            openHeight: row.compactHeight
            actions: [{
                key: "cancel",
                text: row.puttingBack ? "Putting back..."
                    : row.stopping ? (root.registry !== null ? root.registry.backgroundSaveStopping(row.tag) : "")
                    : "Cancel",
                enabled: !row.stopping && !row.puttingBack
            }]
            onActionTriggered: key => {
                if (key === "cancel") {
                    row.modelData.cancelWrite();
                }
            }
        }
    }

    Repeater {
        id: resultRows
        model: root.results
        PassiveProgress {
            id: resultRow
            required property var modelData
            objectName: "backgroundResultRow"
            Layout.fillWidth: true
            readonly property string kind: resultRow.modelData.kind ?? ""
            readonly property bool staged: resultRow.modelData.staged === true
            running: true
            summary: resultRow.modelData.text ?? ""
            wrapsSummary: true
            done: resultRow.kind === "whole" || resultRow.kind === "partial" ? 1 : 0
            total: 1
            hasDetail: false
            cancellable: false
            offersMore: false
            openHeight: resultRow.compactHeight
            actions: {
                const open = {key: "open", text: "Open " + (resultRow.modelData.page ?? "")};
                const discard = {key: "discard", text: "Discard the rest"};
                const details = {key: "details", text: "Show details"};
                const close = {key: "close", text: "Close"};
                // Cut off partway: part of it may be on the stick. The page
                // offers Undo Last Save and Save; nothing is discarded here.
                if (resultRow.modelData.interrupted === true) {
                    return [open, close];
                }
                switch (resultRow.kind) {
                case "partial":
                    return [details, close];
                case "failed":
                    return resultRow.staged ? [open, close] : [details, close];
                case "cancelled":
                case "pulled":
                    // Not when something was staged since: its page decides.
                    return !resultRow.staged ? [close]
                        : resultRow.modelData.discardable === false ? [open, close] : [open, discard, close];
                default:
                    return [close];
                }
            }
            onActionTriggered: key => {
                switch (key) {
                case "open":
                    root.openSaveRequested(resultRow.modelData);
                    break;
                case "discard":
                    root.discardRestRequested(resultRow.modelData);
                    break;
                case "details":
                    root.detailsRequested(resultRow.modelData);
                    break;
                case "close":
                    root.dismissResultRequested(resultRow.modelData);
                    break;
                }
            }
        }
    }

    Repeater {
        id: jobRows
        model: root.jobs
        PassiveProgress {
            id: jobRow
            required property var modelData
            objectName: "stickJobRow"
            Layout.fillWidth: true

            readonly property var job: jobRow.modelData.controller
            readonly property bool restore: jobRow.modelData.kind === "restore"
            readonly property var result: jobRow.modelData.result ?? ({})
            readonly property bool hasResult: (jobRow.result.kind ?? "").length > 0
            readonly property bool live: jobRow.job !== null
                && (jobRow.restore ? jobRow.job.restoring === true : jobRow.job.busy === true)
            readonly property bool deciding: !jobRow.restore && jobRow.job !== null
                && jobRow.job.pendingCancelDecision === true && jobRow.job.busy !== true
            readonly property bool inFront: jobRow.job !== null && root.frontController === jobRow.job
            readonly property string name: (jobRow.modelData.stickName ?? "").length > 0
                ? "USB Stick " + jobRow.modelData.stickName : "The stick"
            readonly property string nameInLine: (jobRow.modelData.stickName ?? "").length > 0
                ? jobRow.name : "the stick"
            // What the backup controller ran last (verify, compact or a
            // backup), for the words of its result.
            property string lastActivity: ""
            readonly property string activityNow: jobRow.restore || jobRow.job === null ? "" : (jobRow.job.activity ?? "")
            onActivityNowChanged: {
                if (jobRow.activityNow.length > 0 && jobRow.activityNow !== "decide") {
                    jobRow.lastActivity = jobRow.activityNow;
                }
            }
            // A run ends (busy goes) a moment before its outcome is told:
            // the row stays meanwhile, rather than closing and opening again.
            property bool ending: false
            onLiveChanged: {
                if (!jobRow.live) {
                    jobRow.ending = true;
                    Qt.callLater(() => { jobRow.ending = false; });
                }
            }
            // Made with the job already running (its page was left): the
            // row starts here, so it opens as a run that starts does.
            property bool ready: false
            Component.onCompleted: {
                jobRow.ready = true;
                // Made after the job ended (it ended with no page): its
                // line, not a panel.
                if (jobRow.hasResult) {
                    jobRow.minimise();
                    jobRow.modelData.resultShown();
                }
            }

            running: jobRow.ready && !jobRow.inFront
                && (jobRow.live || jobRow.deciding || jobRow.hasResult || jobRow.ending)
            onRunningChanged: root.jobRowsShown += jobRow.running ? 1 : -1
            Component.onDestruction: {
                if (jobRow.running) {
                    root.jobRowsShown -= 1;
                }
            }
            opensOnStart: true
            // A result is one line: nothing more to open.
            offersMore: !jobRow.hasResult
            titleOpens: !jobRow.inFront
            onTitleClicked: root.openJobRequested(jobRow.modelData)

            // The question comes to the person, wherever they are.
            onDecidingChanged: {
                if (jobRow.deciding && jobRow.running) {
                    jobRow.open();
                }
            }
            // How it ended: one line, said here, so the page does not say
            // it again.
            onHasResultChanged: {
                if (jobRow.hasResult) {
                    jobRow.minimise();
                    jobRow.modelData.resultShown();
                }
            }

            function phaseLabel(phase) {
                switch (phase) {
                case "scanning": return "Scanning stick";
                case "reading": return "Reading stick";
                case "database": return "Capturing database";
                case "writing": return jobRow.restore ? "Restoring files" : "Writing index";
                case "verifying": return "Verifying";
                case "compacting": return "Compacting";
                case "analyzing": return "Comparing with the drive";
                case "comparing": return "Reading existing files";
                case "removing": return "Removing extras";
                case "flushing": return "Writing out to the drive";
                case "checking": return "Checking the library";
                default: return "Working";
                }
            }
            // A restore that removes extras says so once it gets there.
            property bool sawRemoving: false
            readonly property string phaseNow: jobRow.job !== null ? (jobRow.job.phase ?? "") : ""
            onPhaseNowChanged: {
                if (jobRow.phaseNow === "removing") {
                    jobRow.sawRemoving = true;
                }
            }
            readonly property var phases: jobRow.restore
                ? (jobRow.sawRemoving ? ["analyzing", "comparing", "writing", "removing", "flushing", "checking"]
                                      : ["analyzing", "comparing", "writing", "flushing", "checking"])
                : jobRow.activityNow === "backup" ? ["scanning", "reading", "database", "writing", "verifying"]
                : jobRow.phaseNow.length > 0 ? [jobRow.phaseNow] : []
            readonly property string fileCount: jobRow.job !== null && jobRow.job.filesTotal > 0
                ? jobRow.job.filesDone + " of " + jobRow.job.filesTotal : ""

            readonly property string resultText: {
                const r = jobRow.result;
                const said = r.message ?? "";
                if (jobRow.restore) {
                    switch (r.kind) {
                    case "done": return "Restore onto " + jobRow.nameInLine + " is done.";
                    case "removed": return jobRow.name + " was removed during the restore. "
                        + "Its library may be half restored. Plug it in and restore again.";
                    case "removedUnchanged": return jobRow.name + " was removed before the restore wrote anything. "
                        + "The stick is as it was; restore again when it is back.";
                    case "cancelled": return "The restore onto " + jobRow.nameInLine + " was cancelled. "
                        + "The files already restored are complete; restore again to finish.";
                    case "cancelledUnflushed": return "The restore onto " + jobRow.nameInLine + " was cancelled. "
                        + "The files restored so far may not all be on the drive; restore again.";
                    case "cancelledUntouched": return "The restore onto " + jobRow.nameInLine
                        + " was cancelled before anything was written. The stick is as it was.";
                    // The run wrote nothing, but an earlier restore had
                    // (#232): the stick is still half restored.
                    case "removedStillPartly": return jobRow.name + " was removed again before the restore wrote anything more. "
                        + "It is still only partly restored; plug it in and carry on, or restore again.";
                    case "cancelledStillPartly": return "The restore onto " + jobRow.nameInLine
                        + " was cancelled before anything more was written. It is still only partly restored; "
                        + "restore again to finish it.";
                    default: return said.length > 0 ? said : "The restore did not finish.";
                    }
                }
                switch (r.kind) {
                case "done":
                    return jobRow.lastActivity === "verify" ? "The check of the backup of " + jobRow.nameInLine + " is done."
                        : jobRow.lastActivity === "compact" ? "Compacting the backup of " + jobRow.nameInLine + " is done."
                        : "Backup of " + jobRow.nameInLine + " is done.";
                case "unread": {
                    const unread = r.unread ?? 0;
                    return "Backup of " + jobRow.nameInLine + (unread > 0
                        ? " finished with " + unread + (unread === 1 ? " file" : " files") + " unread. "
                        : " finished, but part of the stick could not be read. ")
                        + "Open Full Stick Backup for details, and back up again.";
                }
                case "filesUnread":
                    return "Backup of " + jobRow.nameInLine + " finished, but some files could not be read. "
                        + "Open Full Stick Backup for details, and back up again.";
                case "kept": return "Cancelled. What was copied is kept.";
                case "discarded": return "Cancelled. What was copied is discarded.";
                case "cancelled": return said.length > 0 ? said : "Cancelled.";
                case "removed": return jobRow.name + " was removed during the backup. "
                    + "What was copied is kept; back up again when it is back.";
                case "removedUnchanged": return jobRow.name + " was removed during the backup. "
                    + "The backup is as it was; back up again when it is back.";
                default: return said.length > 0 ? said : "The backup did not finish.";
                }
            }
            readonly property string openText: jobRow.restore ? "Open Restore a Stick Backup" : "Open Full Stick Backup"
            readonly property var resultActions: {
                const kind = jobRow.result.kind;
                const close = {key: "close", text: "Close"};
                const open = {key: "open", text: jobRow.openText};
                if (kind === "done") {
                    return jobRow.restore ? [close] : [{key: "showInFolder", text: "Show in Folder"}, close];
                }
                if (kind === "kept" || kind === "discarded" || kind === "removedUnchanged"
                        || (kind === "removed" && !jobRow.restore) || (kind === "cancelled" && !jobRow.restore)) {
                    return [close];
                }
                return [open, close];
            }

            summary: jobRow.hasResult ? jobRow.resultText
                : jobRow.deciding && (jobRow.modelData.notice ?? "").length > 0 ? jobRow.modelData.notice
                : jobRow.deciding ? "The backup of " + jobRow.nameInLine + " stopped. Keep what was copied?"
                : jobRow.restore ? "Restoring a backup to " + jobRow.nameInLine + ": " + jobRow.phaseLabel(jobRow.phaseNow)
                    + (jobRow.fileCount.length > 0 ? ", " + jobRow.fileCount + " files" : "")
                : jobRow.activityNow === "verify" ? "Checking the backup of " + jobRow.nameInLine
                : jobRow.activityNow === "compact" ? "Compacting the backup of " + jobRow.nameInLine
                : jobRow.activityNow === "decide" ? "Finishing the backup of " + jobRow.nameInLine
                : "Backing up " + jobRow.nameInLine + ": " + jobRow.phaseLabel(jobRow.phaseNow)
                    + (jobRow.fileCount.length > 0 ? ", " + jobRow.fileCount + " files" : "")
            done: jobRow.hasResult ? (jobRow.result.kind === "done" ? 1 : 0)
                : jobRow.deciding ? 0
                : jobRow.job === null ? 0
                : jobRow.job.bytesTotal > 0 ? jobRow.job.bytesDone : jobRow.job.filesDone
            total: jobRow.hasResult || jobRow.deciding ? 1
                : jobRow.job === null ? 0
                : jobRow.job.bytesTotal > 0 ? jobRow.job.bytesTotal : jobRow.job.filesTotal
            steps: jobRow.hasResult || jobRow.deciding ? [] : jobRow.phases.map((phase, i) => {
                const at = jobRow.phases.indexOf(jobRow.phaseNow);
                return {
                    label: jobRow.phaseLabel(phase),
                    state: at < 0 ? (i === 0 ? "now" : "later") : i < at ? "done" : i === at ? "now" : "later",
                    count: i === at ? jobRow.fileCount : ""
                };
            })
            detail: jobRow.hasResult || jobRow.deciding || jobRow.job === null ? "" : (jobRow.job.currentFile ?? "")
            // The controller's own line, when the summary is not already it.
            note: jobRow.hasResult ? ((jobRow.result.message ?? "") === jobRow.resultText ? "" : (jobRow.result.message ?? ""))
                : jobRow.deciding ? "Keep it, and the next backup continues from here, or discard it. "
                    + "Nothing on the stick is affected either way."
                : jobRow.restore ? "Stops after the file in hand. The files already restored are complete."
                : jobRow.activityNow === "backup" ? "Stops after the current file." : ""
            openHeight: jobRow.compact ? jobRow.compactHeight : jobRow.heightForLines(6)
            cancellable: jobRow.live && jobRow.activityNow !== "decide"
            onCancelRequested: jobRow.job.cancel()
            actions: jobRow.hasResult ? jobRow.resultActions
                : jobRow.deciding ? [{key: "keep", text: "Keep what was copied"}, {key: "discard", text: "Discard"}]
                : []
            onActionTriggered: key => {
                switch (key) {
                case "keep":
                    jobRow.job.keepPartial();
                    break;
                case "discard":
                    jobRow.job.discardPartial();
                    break;
                case "showInFolder":
                    root.showFolderRequested(jobRow.modelData);
                    break;
                case "open":
                    root.openJobRequested(jobRow.modelData);
                    break;
                case "close":
                    jobRow.modelData.dismiss();
                    break;
                }
            }
        }
    }
}
