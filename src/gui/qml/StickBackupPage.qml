// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Per-stick "Full Stick Backup" (see docs/stick-backup-plan.md; backing up
// and restoring both graduated from experimental on 2026-09-17). Backs the
// whole stick up into one browsable .zip on this computer and keeps it
// current incrementally; restore hands off to RestoreStickBackupPage
// with this stick preselected.
//
// `controller` is untyped and required, like FormatUsbPage's: a plain JS
// object stands in for the whole StickBackupController in
// tests/qml/tst_StickBackupPage.qml.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    required property var appSettingsController
    required property var controller
    // The page this was opened from when that is not Home (Library
    // Health's "Back Up First"), for the breadcrumb. From Home it is
    // empty: the stick is all there is between the house and this page.
    property string hubLabel: ""
    // "" or the DJ software the global guard currently sees; the page
    // shows the refusal banner from this so it reacts within the guard's
    // 3 s poll, not only when the controller last refreshed.
    property string conflictingSoftware: ""

    // The home screen's advisor; null: nothing is said of what a backup
    // replaces.
    property var backupAdvisor: null
    // Its word on this stick, while it is about the file Back Up Now
    // updates, as that file is now: after a backup it is out of date.
    readonly property var ownBackupAdvice: {
        const all = root.backupAdvisor ? root.backupAdvisor.advice : null;
        const advice = all ? all[root.controller.stickRoot] : null;
        return advice && root.hasBackup && advice.backupPath === root.controller.archivePath
            && advice.backupCreatedAt === root.lastBackup.createdAt ? advice : null;
    }
    readonly property string replacedLibrary: root.ownBackupAdvice === null ? ""
        : root.ownBackupAdvice.state === "behind-backup" ? "This stick's backup holds a newer library than this stick."
        : root.ownBackupAdvice.state === "different-library" ? "This stick's backup holds a different library."
        : root.ownBackupAdvice.newerUnknown === true ? "The library on this stick is not the one in its last backup, and "
            + "Seabass cannot tell which is newer."
        : ""
    signal restoreRequested(string stickLabel, string stickRoot, string archivePath)

    readonly property var lastBackup: controller.lastBackup || ({})
    readonly property var since: controller.sinceLastBackup || ({})
    readonly property var dead: controller.deadSpace || ({})
    readonly property bool hasBackup: lastBackup.exists === true
    // The name in the field points at no backup yet while there is one
    // under another name, of this stick or perhaps of another one with its
    // name: Back Up Now starts a new backup, and this is the file that
    // stays as it is.
    readonly property string keptArchiveName: (!root.hasBackup && lastBackup.keptArchiveName) ? lastBackup.keptArchiveName : ""
    readonly property string blockedBy: root.conflictingSoftware.length > 0 ? root.conflictingSoftware : (controller.blockedBy || "")
    // Not while the page is still working out what changed since the last
    // backup: the plan Back Up Now would run is that answer.
    readonly property bool canBackUp: !controller.busy && !controller.previewing && !controller.pendingCancelDecision
        && root.blockedBy.length === 0 && root.otherJobRefusal.length === 0
        && since.enoughFreeSpace !== false && !(lastBackup.error && lastBackup.error.length > 0)
        && root.updateRefusal.length === 0
    // Why this backup is not updated or not compacted (write-protected, or
    // a link); empty for every other one. An error already says it.
    readonly property string updateRefusal: (lastBackup.error || "").length === 0 ? (lastBackup.updateRefusal || "") : ""
    readonly property string compactRefusal: lastBackup.compactRefusal || ""
    // Another backup or a restore runs, of this stick or another one: one
    // at a time (#342). Or an import writes to this stick. The sentence the
    // code refuses with, so the button says before it is pressed what
    // pressing it would.
    property var stickJobs: StickJobs
    // This page shows its job itself: the bar at the foot of the window
    // leaves it out while the page is in front.
    readonly property bool showsStickJob: true
    readonly property string otherJobRefusal: !root.stickJobs ? ""
        : (root.stickJobs.startRefusal || (root.stickJobs.importing
            ? root.stickJobs.importRefusal("backup", root.controller.stickRoot || "") : ""))

    SeabassDialog {
        id: replaceCollidingDialog
        title: "Replace another stick's backup?"
        standardButtons: Dialog.Cancel | Dialog.Ok
        onAccepted: root.controller.replaceCollidingBackup()

        ColumnLayout {
            spacing: 8
            SelectableText {
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: "\"" + root.controller.nameCollidedWith + "\" already has a backup under this name. "
                      + "Replacing it deletes that backup from this computer and starts a fresh one for "
                      + root.stickLabel + "."
            }
            SelectableText {
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                color: Theme.textMuted
                // Said plainly because the alternative is already chosen
                // and working: nobody has to do this.
                text: "You do not need to. This stick is already being backed up under a name of its own, "
                      + "and both backups can exist side by side."
            }
        }
    }

    Component.onCompleted: {
        // Opened again on a backup that went on without its page (#342):
        // the same controller, live, is not configured afresh, and what
        // it said meanwhile is said now.
        const resumed = controller.busy === true || controller.pendingCancelDecision === true;
        // The game's wait joins a backup that is already running.
        if (root.waitingForBackup) {
            root.beginWait();
        }
        if (controller.configure && !resumed) {
            controller.configure(root.stickLabel, root.rekordboxPath, root.enginePath,
                                 root.appSettingsController.stickBackupDirectory);
        }
        if ("objectName" in root.controller && root.stickJobs && root.stickJobs.takeUnseen) {
            for (const item of root.stickJobs.takeUnseen(root.controller)) {
                if (item.kind === "verifyFailed") {
                    verifyFailedDialog.ask(item.message, item.backup);
                } else {
                    messagePopup.show(item.message, item.isError);
                }
            }
        }
        if (controller.pendingCancelDecision === true && controller.busy !== true) {
            cancelDecisionDialog.open();
        }
    }

    function friendlyTimestamp(iso) {
        if (!iso) return "";
        var d = new Date(iso);
        return isNaN(d.getTime()) ? iso : d.toLocaleString(Qt.locale(), "d MMM yyyy, HH:mm");
    }

    function statusBadge(status) {
        switch (status) {
        case "complete": return {label: "VERIFIED", color: Theme.good, tip: "Every entry was checked against its checksum when this backup was written."};
        case "update-unfinished": return {label: "NOT UP TO DATE", color: Theme.textMuted, tip: Theme.unfinishedUpdateText(root.lastBackup.libraryFrom)};
        case "partial-cancelled": return {label: "INCOMPLETE", color: Theme.warnIcon, tip: "The last backup was cancelled and kept; the next run continues from there."};
        case "partial-conflict":
        case "partial-db-too-large": return {label: "INCOMPLETE", color: Theme.warnIcon, tip: Theme.libraryNotReadText(status, root.lastBackup.libraries)};
        case "partial-skipped": return {label: "INCOMPLETE", color: Theme.warnIcon, tip: "Some files could not be read, so they are missing here or are from an earlier backup. Back up again to complete it."};
        default: return {label: "", color: Theme.textMuted, tip: ""};
        }
    }

    function phaseLabel(phase) {
        switch (phase) {
        case "scanning": return "Scanning stick";
        case "reading": return "Reading stick";
        case "database": return "Capturing database";
        case "writing": return "Writing index";
        case "verifying": return "Verifying";
        case "compacting": return "Compacting";
        default: return "Working";
        }
    }

    MessagePopup { id: messagePopup; objectName: "messagePopup" }
    // Another instance is editing one of the libraries this operation
    // would write; "Remove Lock" re-runs the refused action.
    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: {
            EditSessionRegistry.removeLock(lockedDialog.libraryId);
            root.controller.retryLockedAction();
        }
    }
    // What the game shows while a backup runs ("Play while you wait"): the
    // page's own progress report feeds it, nothing is computed twice.
    // The report's fraction is the current phase's only and starts again at
    // every phase; the game gets the whole run, so its ring never goes back.
    readonly property real backupShare: {
        const phases = backupReport.phases;
        const at = phases.indexOf(backupReport.phase);
        const within = backupReport.indeterminate ? 0 : backupReport.fraction;
        if (phases.length < 2 || at < 0) {
            return backupReport.indeterminate ? -1 : within;
        }
        return (at + within) / phases.length;
    }
    WaitingJob {
        id: waitJob
        objectName: "backupWaitingJob"
    }
    // A backup only: Verify and Compact are short and are not a backup.
    readonly property bool waitingForBackup: root.controller.busy === true && root.controller.activity === "backup"
    function beginWait() {
        waitJob.begin(qsTr("Backup"));
        // begin() starts the job at "unknown"; the run may be well on already.
        waitJob.progress = Qt.binding(() => root.backupShare);
    }
    function beginOrEndWait() {
        if (waitingForBackup) {
            // The backup goes on (a pulled stick back, #232): what was said
            // about the pulled stick is no longer true.
            messagePopup.close();
            beginWait();
        } else {
            // A run that stops without an outcome (cancelled with a decision
            // left, or no result at all) still ends the wait. The outcome,
            // when there is one, is said in the same turn and comes first.
            Qt.callLater(() => {
                if (!root.waitingForBackup && waitJob.state === WaitingJob.Running) {
                    waitJob.fail(qsTr("The backup stopped."));
                }
            });
        }
    }
    onWaitingForBackupChanged: beginOrEndWait()
    Loader {
        id: gameLoader
        objectName: "gameLoader"
        active: false
        sourceComponent: GameWindow {
            job: waitJob
            onVisibleChanged: if (!visible) Qt.callLater(() => { gameLoader.active = false; })
        }
    }
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: ("objectName" in root.controller) ? root.controller : null
        ignoreUnknownSignals: true
        function onOutcome(kind, message, unread) {
            if (kind === "done" || kind === "unread") {
                waitJob.finish(qsTr("Backup done"));
            } else {
                // Cancelled, removed or failed: the wait is over, not celebrated.
                waitJob.fail(message);
            }
        }
        function onLockRefused(holder, libraryId) {
            lockedDialog.openFor(libraryId, holder);
        }
        function onActionFeedback(message, isError) {
            messagePopup.show(message, isError);
        }
        function onPendingCancelDecisionChanged() {
            if (root.controller.pendingCancelDecision) {
                cancelDecisionDialog.open();
            } else if (cancelDecisionDialog.opened) {
                // Answered elsewhere (the bar at the foot of the window):
                // one question, asked once.
                cancelDecisionDialog.close();
            }
        }
        function onVerifyFailed(detail, backup) {
            // Another stick is there now: asked on its own stick's page
            // (StickJobs keeps it).
            if (backup.anotherStickThere !== true) {
                verifyFailedDialog.ask(detail, backup);
            }
        }
        function onHalfRestoredStick(info) {
            halfRestoredDialog.info = info;
            halfRestoredDialog.open();
        }
    }

    // ---- A stick a restore did not finish (#232) ----
    //
    // A backup of it keeps the half-restored state. Over the very backup
    // the restore came from, it replaces the good copy, so New Backup,
    // into a file of its own, is the default and Update Anyway is never
    // focused. Into any other file it is one question: back up or not.
    SeabassDialog {
        id: halfRestoredDialog
        objectName: "halfRestoredDialog"
        property var info: ({})
        readonly property bool sameBackup: halfRestoredDialog.info.sameBackup === true
        severity: SeabassDialog.Question
        closePolicy: Popup.NoAutoClose
        title: "This stick is only partly restored"
        headline: halfRestoredDialog.info.unknown === true
            ? "Seabass could not read its note of unfinished restores, so this stick may be only partly restored. "
              + "Back it up anyway?"
            : halfRestoredDialog.sameBackup
                ? "A restore from this backup did not finish on this stick. Updating the backup now would replace "
                  + "its good copy with the half-restored stick."
                : "A restore from \"" + (halfRestoredDialog.info.backupName || "") + "\" did not finish on this "
                  + "stick. Back it up anyway?"
        detailText: halfRestoredDialog.sameBackup
            ? "New Backup writes a separate backup and keeps this one as it is. Restore the stick again to finish it."
            : ""
        function applyDefaultButton() {
            halfRestoredDialog.markFooterDefault(halfRestoredDialog.sameBackup ? newBackupButton : backUpAnywayButton);
        }
        onSameBackupChanged: halfRestoredDialog.applyDefaultButton()
        Component.onCompleted: halfRestoredDialog.applyDefaultButton()
        onOpened: {
            halfRestoredDialog.applyDefaultButton();
            Qt.callLater(halfRestoredDialog.focusDefaultFooterButton);
        }
        footer: DialogButtonBox {
            Button {
                id: newBackupButton
                objectName: "halfRestoredNewBackupButton"
                visible: halfRestoredDialog.sameBackup
                text: "New Backup"
                focus: halfRestoredDialog.sameBackup
                onActiveFocusChanged: if (activeFocus) halfRestoredDialog.selectFooterButton(newBackupButton)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                onClicked: {
                    halfRestoredDialog.close();
                    root.controller.backUpToNewFile();
                }
            }
            Button {
                id: backUpAnywayButton
                objectName: "halfRestoredBackUpButton"
                visible: !halfRestoredDialog.sameBackup
                text: "Back Up"
                focus: !halfRestoredDialog.sameBackup
                onActiveFocusChanged: if (activeFocus) halfRestoredDialog.selectFooterButton(backUpAnywayButton)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                onClicked: {
                    halfRestoredDialog.close();
                    root.controller.backUpAnyway(halfRestoredDialog.info.archive || "");
                }
            }
            Button {
                objectName: "halfRestoredCancelButton"
                text: "Cancel"
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
                onClicked: halfRestoredDialog.close()
            }
            Button {
                // Never the default and never focused: it overwrites the
                // good copy.
                objectName: "halfRestoredUpdateAnywayButton"
                visible: halfRestoredDialog.sameBackup
                text: "Update Anyway"
                focusPolicy: Qt.NoFocus
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    halfRestoredDialog.close();
                    root.controller.backUpAnyway(halfRestoredDialog.info.archive || "");
                }
            }
        }
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it,
        // 4px under Breeze and 6 under the default style, and that is
        // exactly how far right of the body the breadcrumb used to sit.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }
        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 12
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                middleLabel: root.hubLabel
                title: "Full Stick Backup"
                // Always: the backup goes on without this page (#342).
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            // Said, not only spun: a 20-pixel spinner at the far end of the
            // header went unnoticed next to a Back Up Now that did nothing.
            RowLayout {
                objectName: "previewBanner"
                visible: root.controller.previewing === true
                spacing: Theme.tightSpacing
                SeabassBusyIndicator { running: parent.visible; implicitWidth: Theme.scaled(24); implicitHeight: Theme.scaled(24) }
                Label {
                    textFormat: Text.PlainText
                    text: "Checking what has changed since the last backup"
                    color: Theme.text
                }
            }
        }
    }

    // ---- Cancel decision: keep for later or discard ----
    SeabassDialog {
        id: cancelDecisionDialog
        objectName: "cancelDecisionDialog"
        severity: SeabassDialog.Question
        closePolicy: Popup.NoAutoClose
        title: "Backup stopped"
        headline: root.hasBackup
            ? "Keep the new music that was copied, and the next backup continues from here, or discard it. "
              + "The rest of your backup stays as it was either way."
            : "The files copied so far are complete. Keep them, and the next backup continues from here, "
              + "or discard them and remove the partial backup file."
        detailText: "Nothing on the stick is affected either way."
        // Said out loud, because nothing else here gets it right.
        // SeabassDialog marks the LAST button when a dialog names no
        // default, on the assumption that the way out is declared last --
        // true of every other footer, and false of this one, where the
        // last button is the destructive answer.
        //
        // Reapplied on every open because selectFooterButton() assigns
        // `highlighted` on every footer button as focus moves, which
        // discards any binding a Button declared for itself, and since Qt
        // 6.11 DialogButtonBox re-highlights on every polish as well
        // (SeabassDialog.markFooterDefault).
        // `focus: true` on the safe button is what makes the default hold
        // by construction rather than by being declared first, the way
        // MessageDialog does it.
        function applyDefaultButton() {
            cancelDecisionDialog.markFooterDefault(keepPartialButton);
        }
        Component.onCompleted: cancelDecisionDialog.applyDefaultButton()
        // Both this and SeabassDialog's own onOpened run -- a derived
        // handler for the same signal does not replace the base file's --
        // so the focus call below is a deliberate duplicate. Qt.callLater
        // coalesces the two into one.
        onOpened: {
            cancelDecisionDialog.applyDefaultButton();
            Qt.callLater(cancelDecisionDialog.focusDefaultFooterButton);
        }
        footer: DialogButtonBox {
            Button {
                id: keepPartialButton
                objectName: "keepPartialButton"
                text: "Keep for Later"
                focus: true
                onActiveFocusChanged: if (activeFocus) cancelDecisionDialog.selectFooterButton(keepPartialButton)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                id: discardPartialButton
                objectName: "discardPartialButton"
                text: root.hasBackup ? "Discard This Update" : "Delete Partial Backup"
                onActiveFocusChanged: if (activeFocus) cancelDecisionDialog.selectFooterButton(discardPartialButton)
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    cancelDecisionDialog.close();
                    root.controller.discardPartial();
                }
            }
        }
        onAccepted: root.controller.keepPartial()
    }

    // ---- A backup that failed verification ----
    //
    // A decision, not a message: a backup whose files do not match what was
    // written is worse than none, because the next restore would put them
    // back. Keep exists because deleting means the next backup copies the
    // whole stick again, which for one damaged file on a large stick is a
    // lot to pay -- but keeping it must not sound like a repair, because an
    // incremental backup only re-copies files that changed on the stick, and
    // a damaged copy of an unchanged file stays damaged.
    //
    // Keep is the default, and what Return does: one bad file among
    // thousands may leave this the only copy of all the others, and a
    // deletion cannot be undone (#631). The text says what keeping means.
    SeabassDialog {
        id: verifyFailedDialog
        objectName: "verifyFailedDialog"
        property string detail: ""
        // The file that was verified (StickBackupController::verifyFailed):
        // yes deletes that one, whatever the page points at by now (#649).
        property var backup: ({})
        function ask(detail, backup) {
            verifyFailedDialog.detail = detail;
            verifyFailedDialog.backup = backup;
            verifyFailedDialog.open();
        }
        severity: SeabassDialog.Error
        closePolicy: Popup.NoAutoClose
        title: "This backup is likely corrupt"
        headline: verifyFailedDialog.detail + " Restoring from this backup could put damaged files back onto a stick."
        // Not deleted (write-protected, or a link): the reason instead of
        // the advice to delete it.
        readonly property string refusal: verifyFailedDialog.backup.deleteRefusal || ""
        detailText: verifyFailedDialog.refusal.length > 0
            ? verifyFailedDialog.refusal
            : "Delete Backup removes this file; a new backup under its name copies the whole stick again. "
              + "Keep Failed Backup saves copying everything again, but the next backup only copies files that changed on the "
              + "stick, so damaged files in it may stay damaged. Run Verify again before relying on it."
        // Assigned rather than declared: selectFooterButton() writes
        // `highlighted` on every footer button as focus moves, so a
        // declared `highlighted: true` is discarded the first time anyone
        // tabs or arrows. Reapplied on every open for the same reason.
        function applyDefaultButton() {
            verifyFailedDialog.markFooterDefault(keepFailedBackupButton);
        }
        Component.onCompleted: verifyFailedDialog.applyDefaultButton()
        // Both this and SeabassDialog's own onOpened run -- a derived
        // handler for the same signal does not replace the base file's --
        // so the focus call below is a deliberate duplicate. Qt.callLater
        // coalesces the two into one.
        onOpened: {
            verifyFailedDialog.applyDefaultButton();
            Qt.callLater(verifyFailedDialog.focusDefaultFooterButton);
        }
        footer: DialogButtonBox {
            Button {
                id: deleteFailedBackupButton
                objectName: "deleteFailedBackupButton"
                text: "Delete Backup"
                enabled: verifyFailedDialog.refusal.length === 0
                onActiveFocusChanged: if (activeFocus) verifyFailedDialog.selectFooterButton(deleteFailedBackupButton)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                id: keepFailedBackupButton
                objectName: "keepFailedBackupButton"
                text: "Keep Failed Backup"
                focus: true
                onActiveFocusChanged: if (activeFocus) verifyFailedDialog.selectFooterButton(keepFailedBackupButton)
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
        onAccepted: root.controller.deleteBackup(verifyFailedDialog.backup.path || "", verifyFailedDialog.backup.stamp || "")
    }

    // ---- Compaction ----
    SeabassDialog {
        id: compactDialog
        objectName: "compactDialog"
        property var preflight: ({})
        // The backup could not be looked at: there are no figures to show.
        readonly property bool preflightFailed: (compactDialog.preflight.error ?? "").length > 0
        severity: SeabassDialog.Question
        title: "Compact " + root.stickLabel + ".zip?"
        headline: "Rewrites the backup without the space left behind by replaced and removed files."
        detailText: "Every file is checked against its checksum on the way."
        // Named, not inferred. `focus: true` on the accept button was
        // enough on Linux and is not enough everywhere: measured on
        // Windows, the footer came back [Compact, Cancel] in that order
        // with focus AND highlight both on Cancel. Nothing had marked a
        // default by the time the dialog opened, so SeabassDialog's
        // fallback took the LAST button -- which is Cancel here -- and
        // Return then cancelled a compaction the user had just asked
        // for. The highlight followed focus correctly throughout; the
        // input to that contract was simply wrong.
        //
        // Only when it can be pressed: footerButtons() skips a disabled
        // button, so with no room to compact the default must fall to
        // Cancel, and marking a disabled Compact would fight that.
        //
        // Reapplied on every open because selectFooterButton() assigns
        // `highlighted` across the footer as focus moves, and because
        // `enabled` depends on the preflight this dialog is opened with.
        function applyDefaultButton() {
            compactDialog.markFooterDefault(compactAcceptButton.enabled ? compactAcceptButton : compactCancelButton);
        }
        Component.onCompleted: compactDialog.applyDefaultButton()
        // Runs alongside SeabassDialog's own onOpened rather than
        // replacing it, so the focus call is repeated deliberately;
        // Qt.callLater coalesces the two.
        onOpened: {
            compactDialog.applyDefaultButton();
            Qt.callLater(compactDialog.focusDefaultFooterButton);
        }
        footer: DialogButtonBox {
            Button {
                id: compactAcceptButton
                objectName: "compactAcceptButton"
                text: "Compact"
                // Unlike the other two, this dialog only ever opens
                // because the user asked for it, so Return confirming is
                // what they came for. applyDefaultButton() above is what
                // makes that true; this only saves a frame of the wrong
                // button holding focus before it runs.
                focus: true
                enabled: compactDialog.preflight.enoughFreeSpace === true && compactDialog.preflight.reclaimableBytes > 0
                onActiveFocusChanged: if (activeFocus) compactDialog.selectFooterButton(compactAcceptButton)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                id: compactCancelButton
                objectName: "compactCancelButton"
                text: "Cancel"
                onActiveFocusChanged: if (activeFocus) compactDialog.selectFooterButton(compactCancelButton)
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
        onAccepted: root.controller.compact()
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 10
            GridLayout {
                columns: 2
                columnSpacing: 12
                rowSpacing: 4
                Label { textFormat: Text.PlainText; text: "Reclaims"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                Label {
                    textFormat: Text.PlainText
                    objectName: "compactReclaimsLabel"
                    font.family: Theme.dataFamily
                    // What compacting frees exactly, not the dead bytes: the
                    // rewritten central directory can be a little larger.
                    text: Theme.humanBytes(compactDialog.preflight.reclaimableBytes || 0) + "  ("
                        + Math.round((compactDialog.preflight.reclaimableBytes || 0)
                                     / Math.max(1, compactDialog.preflight.archiveBytes || 0) * 100) + "%)"
                }
                Label { textFormat: Text.PlainText; visible: !compactDialog.preflightFailed; text: "Needs free space"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                Label {
                    textFormat: Text.PlainText
                    objectName: "compactSpaceLabel"
                    visible: !compactDialog.preflightFailed
                    font.family: Theme.dataFamily
                    color: compactDialog.preflight.enoughFreeSpace === true ? Theme.text : Theme.danger
                    text: Theme.humanBytes(compactDialog.preflight.requiredFreeBytes) + "  ·  "
                        + (compactDialog.preflight.availableFreeBytes !== undefined
                           ? Theme.humanBytes(compactDialog.preflight.availableFreeBytes) + " available"
                           : "free space could not be measured")
                }
            }
            WarningBanner {
                objectName: "compactErrorBanner"
                visible: compactDialog.preflightFailed
                text: "The backup could not be checked: " + (compactDialog.preflight.error ?? "")
            }
            WarningBanner {
                visible: compactDialog.preflight.enoughFreeSpace === false
                    && compactDialog.preflight.availableFreeBytes !== undefined
                text: "Not enough free space on this drive. Compacting writes a fresh copy of the backup before "
                    + "removing the old one, so it needs room for both. Free some space and try again. The "
                    + "backup is complete and usable as it is."
            }
            SelectableText {
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                text: "The current backup stays intact until the new one is complete. The stick isn't needed for this."
            }
        }
    }

    PageScrollView {
        anchors.fill: parent
        anchors.margins: 16

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            // ---- Refusal / running banners ----
            Rectangle {
                Layout.fillWidth: true
                visible: root.blockedBy.length > 0
                implicitHeight: blockedLabel.implicitHeight + 16
                radius: Theme.cornerRadius
                color: Theme.dangerBg
                border.color: Theme.dangerBorder
                Label {
                    textFormat: Text.PlainText
                    id: blockedLabel
                    objectName: "blockedBanner"
                    anchors.fill: parent
                    anchors.margins: 8
                    wrapMode: Text.WordWrap
                    font.bold: true
                    color: Theme.dangerText
                    text: root.blockedBy + " appears to be running: backups are refused until it's closed, so the "
                        + "database can't change while it's being read."
                }
            }
            // The stick is damaged and the backup is still the right
            // move -- it only reads -- but what it captures is whatever
            // survived, and that has to be said before the press, not
            // discovered at restore time.
            WarningBanner {
                objectName: "emergencyCopyBanner"
                visible: root.controller.stickReadOnly === true
                text: "This stick is mounted read-only, which means its filesystem is damaged. Backing it up "
                    + "still works and is worth doing now, since reading is all a backup does, but this will be "
                    + "an emergency copy: it holds whatever could still be read off a damaged stick, and it "
                    + "is marked as such. Restore it onto a working library only as a last resort."
            }
            WarningBanner {
                objectName: "replacesLibraryBanner"
                visible: root.replacedLibrary.length > 0 && root.controller.busy !== true
                text: root.replacedLibrary + " Backing up now replaces the library in the backup. To keep both, give this "
                    + "backup a new name."
            }
            StickWriteWarning {
                visible: root.controller.backingUp === true
                text: "Backing up. Do not remove the stick until this finishes."
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                visible: root.controller.errorMessage.length > 0
                wrapMode: Text.WordWrap
                color: Theme.danger
                text: root.controller.errorMessage
            }
            RowLayout {
                objectName: "carryOnRow"
                Layout.fillWidth: true
                visible: root.controller.canCarryOn === true
                spacing: 8
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: "The USB Stick is back and checked. Carry on reads it again and shows what the next "
                        + "backup does; nothing is written until you press Back Up Now."
                }
                Button {
                    objectName: "carryOnButton"
                    text: "Carry On"
                    onClicked: root.controller.carryOn()
                }
            }

            // ---- Status ----
            PageSection {
                title: "This Stick's Backup"
                Layout.fillWidth: true
                GridLayout {
                    anchors.fill: parent
                    columns: 2
                    columnSpacing: 16
                    rowSpacing: 6
                    Label { textFormat: Text.PlainText; text: "Last backup"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8
                        Label {
                            textFormat: Text.PlainText
                            objectName: "lastBackupLabel"
                            text: root.hasBackup ? root.friendlyTimestamp(root.lastBackup.createdAt)
                                : root.keptArchiveName.length > 0 ? "No backup under this name yet."
                                : "No backup of this stick yet."
                            color: root.hasBackup ? Theme.text : Theme.textMuted
                        }
                        Label { textFormat: Text.PlainText; visible: root.hasBackup; text: "·"; color: Theme.textMuted }
                        Label { textFormat: Text.PlainText; visible: root.hasBackup; font.family: Theme.dataFamily; text: Theme.humanBytes(root.lastBackup.archiveBytes) }
                        Label { textFormat: Text.PlainText; visible: root.hasBackup; text: "·"; color: Theme.textMuted }
                        Label { textFormat: Text.PlainText; visible: root.hasBackup; font.family: Theme.dataFamily; text: (root.lastBackup.entries || 0) + " files" }
                        StatusBadge {
                            visible: root.hasBackup && root.statusBadge(root.lastBackup.status).label.length > 0
                            label: root.statusBadge(root.lastBackup.status).label
                            badgeColor: root.statusBadge(root.lastBackup.status).color
                            tooltipText: root.statusBadge(root.lastBackup.status).tip
                        }
                        StatusBadge {
                            visible: root.controller.nameCollidedWith.length > 0
                            label: "NAME TAKEN"
                            badgeColor: Theme.warnIcon
                            tooltipText: "\"" + root.controller.nameCollidedWith + "\" already has a backup under "
                                + "this name, so this stick is being backed up under a new one. The other "
                                + "backup stays as it is."
                        }
                        Item { Layout.fillWidth: true }
                    }
                    Item { visible: newBackupNotice.visible }
                    Label {
                        textFormat: Text.PlainText
                        id: newBackupNotice
                        objectName: "newBackupNotice"
                        visible: root.keptArchiveName.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.lastBackup.keptMayBeAnotherSticks === true
                            ? "Back Up Now makes a new full copy of this stick. " + root.keptArchiveName
                                + " may be of another stick with this name, so it stays as it is."
                            : "Back Up Now creates a new backup under this name. " + root.keptArchiveName
                                + " stays as it is."
                    }
                    Label { textFormat: Text.PlainText; text: "Archive"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            elide: Text.ElideMiddle
                            font.family: Theme.dataFamily
                            color: root.hasBackup ? Theme.text : Theme.textMuted
                            text: (root.hasBackup ? "" : "Will be created at ") + root.controller.archivePath
                        }
                        Button {
                            text: "Open Folder"
                            visible: root.hasBackup
                            onClicked: root.controller.openArchiveFolder()
                        }
                        Button {
                            objectName: "useTakenNameButton"
                            text: "Replace it…"
                            visible: root.controller.nameCollidedWith.length > 0
                            enabled: root.controller.busy !== true
                            ToolTip.visible: hovered
                            ToolTip.text: "Delete " + root.controller.nameCollidedWith
                                + "'s backup and use the plain name for this stick instead"
                            onClicked: replaceCollidingDialog.open()
                        }
                        Button {
                            objectName: "historyButton"
                            text: "History"
                            visible: root.hasBackup
                            enabled: root.controller.busy !== true
                            ToolTip.visible: hovered
                            ToolTip.text: "Open a text file listing every update this backup has had"
                            onClicked: root.controller.openChangelog()
                        }
                    }
                }
            }

            // ---- Back up (idle) / progress (running) ----
            PageSection {
                objectName: "backUpFrame"
                title: root.controller.backingUp === true ? "Backing up " + root.stickLabel : "Back Up to This Computer"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 12
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            // Fills the column itself: a nested layout only
                            // grows as far as a visible child can, and while a
                            // backup runs the description below is hidden --
                            // the row then shrank to its content and Cancel
                            // stood in the middle of the section.
                            Item { Layout.fillWidth: true }
                            Label {
                                textFormat: Text.PlainText
                                visible: root.controller.backingUp !== true
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                color: Theme.textMuted
                                text: "Reads the whole stick into one file on this computer. Never writes to the stick."
                            }

                            // Named here rather than afterwards, because
                            // there is no afterwards: the name is written
                            // into the archive's manifest as it is built,
                            // and a zip cannot have one entry rewritten
                            // without repacking the whole file. The name
                            // also picks the archive: a new one starts a
                            // new backup, and the old one stays.
                            RowLayout {
                                visible: root.controller.backingUp !== true
                                Layout.fillWidth: true
                                Layout.topMargin: 4
                                spacing: 8
                                Label {
                                    textFormat: Text.PlainText
                                    text: "Name"
                                    color: Theme.textMuted
                                }
                                TextField {
                                    id: backupNameField
                                    objectName: "backupNameField"
                                    Layout.fillWidth: true
                                    enabled: root.controller.busy !== true
                                    // No placeholder: the field starts out
                                    // holding the stick's name, and this
                                    // style floats a placeholder above a
                                    // filled field as if it were its title
                                    // -- an "Optional, e.g. ..." hint sat
                                    // over "SANDISK_1" and read like the
                                    // label of the box. The hint it used
                                    // to give is beside it.
                                    text: root.controller.backupName
                                    onEditingFinished: root.controller.backupName = text
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    // Says what changing the name does,
                                    // before anybody finds out by
                                    // pressing Back Up Now: a second
                                    // backup, the first one kept. Sized
                                    // like this page's other hints rather
                                    // than by a width of its own: a
                                    // literal wide enough here elides the
                                    // hint on the next font or screen.
                                    objectName: "backupNameHint"
                                    text: "A different name starts a new backup; the current one stays."
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                }
                            }
                        }
                        // Everything in this column hugs the right edge.
                        // Cancel is not here any more: it belongs to the
                        // progress it stops, so the shared ProgressReport
                        // below carries it on its own bottom line (#355).
                        ColumnLayout {
                            spacing: 4
                            Layout.alignment: Qt.AlignTop
                            Button {
                                objectName: "backUpButton"
                                Layout.alignment: Qt.AlignRight
                                visible: root.controller.busy !== true
                                text: "Back Up Now"
                                highlighted: true
                                enabled: root.canBackUp
                                // The name first: where a click does not
                                // take the focus (macOS), the field has
                                // not handed it over yet (#536).
                                onClicked: {
                                    root.controller.backupName = backupNameField.text;
                                    root.controller.backUp();
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.alignment: Qt.AlignRight
                                visible: root.controller.busy !== true && root.blockedBy.length > 0
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                text: "Close " + root.blockedBy + " to continue."
                            }
                        }
                    }

                    Label {
                        textFormat: Text.PlainText
                        objectName: "otherJobRefusalLabel"
                        visible: root.controller.busy !== true && root.otherJobRefusal.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.otherJobRefusal
                    }

                    Label {
                        textFormat: Text.PlainText
                        objectName: "updateRefusalLabel"
                        visible: root.controller.busy !== true && root.updateRefusal.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnIcon
                        text: root.updateRefusal
                    }

                    // Idle: what the next run would do.
                    Flow {
                        visible: root.controller.busy !== true && !root.controller.previewing && root.since.added !== undefined
                        Layout.fillWidth: true
                        spacing: 8
                        Label { textFormat: Text.PlainText; text: root.hasBackup ? "Since last backup" : "First backup"; color: Theme.textMuted }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "sinceLabel"
                            font.family: Theme.dataFamily
                            text: root.hasBackup
                                ? (root.since.added + " added · " + root.since.changed + " changed · " + root.since.removed + " removed"
                                   + (root.since.databaseChanged ? " · database changed" : ""))
                                : ("reads everything: " + Theme.humanBytes(root.since.stickBytes) + ", " + root.since.entriesOnStick + " entries")
                        }
                        SeabassIcon { iconName: "go-next"; size: Theme.iconSizeSmall * 0.5; color: Theme.textMuted }
                        Label {
                            textFormat: Text.PlainText
                            font.family: Theme.dataFamily
                            text: "about " + Theme.humanBytes(root.since.bytesToRead) + " to read"
                                + (root.since.estimatedSeconds >= 0 ? ", " + Theme.humanDuration(root.since.estimatedSeconds) : "")
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: root.controller.busy !== true && root.since.uniformShiftSeconds > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "The stick's timestamps all moved by " + (root.since.uniformShiftSeconds / 3600) + " h since the last "
                            + "backup (a timezone or daylight-saving change), treated as unchanged, not re-read."
                    }
                    RowLayout {
                        visible: root.controller.busy !== true && root.since.freeBytes !== undefined
                        spacing: 6
                        Label {
                            textFormat: Text.PlainText
                            font.pointSize: Theme.fontSmall
                            color: root.since.enoughFreeSpace === false ? Theme.danger : Theme.textMuted
                            text: (root.since.enoughFreeSpace === false ? "Not enough free space on this computer: needs " : "Needs ")
                                + Theme.humanBytes(root.since.bytesToRead) + " free"
                        }
                        Label { textFormat: Text.PlainText; text: "·"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Label {
                            textFormat: Text.PlainText
                            font.pointSize: Theme.fontSmall
                            color: root.since.enoughFreeSpace === false ? Theme.danger : Theme.good
                            font.family: Theme.dataFamily
                            text: Theme.humanBytes(root.since.freeBytes) + " available"
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: root.controller.busy !== true && root.since.estimatedSeconds >= 0
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "Time estimated from this stick's last USB Stick Performance measurement."
                    }

                    // Running: progress.
                    //
                    // This block used to be ninety lines of bar, counts,
                    // rate and ETA written out by hand -- the same
                    // ninety lines as TransferProgressFrame, drifted
                    // apart in small ways nobody could have kept in
                    // step. It is the shared ProgressReport now, and it
                    // carries the Cancel too: on the report's own bottom
                    // line, at the bottom of the progress display, like
                    // every other progress display in the app (#355).
                    ProgressReport {
                        id: backupReport
                        objectName: "backupProgress"
                        visible: root.controller.busy === true && root.controller.activity !== "decide"
                        Layout.fillWidth: true
                        // Moved down here from beside the button: the
                        // phase a run is in belongs next to the bar that
                        // shows how far through it is, not across the
                        // card from it.
                        phases: root.controller.backingUp === true
                            ? ["scanning", "reading", "database", "writing", "verifying"]
                            : (root.controller.phase.length > 0 ? [root.controller.phase] : [])
                        phase: root.controller.phase
                        phaseLabel: root.phaseLabel
                        unitsDone: root.controller.filesDone
                        unitsTotal: root.controller.filesTotal
                        unitName: "files"
                        bytesDone: root.controller.bytesDone
                        bytesTotal: root.controller.bytesTotal
                        bytesPerSecond: root.controller.bytesPerSecond
                        etaSeconds: root.controller.etaSeconds
                        waiting: root.controller.waiting
                        workFraction: root.controller.progressFraction
                        currentItem: root.controller.currentFile
                        cancellable: true
                        onCancelRequested: root.controller.cancel()
                        // What Cancel does, on its tooltip rather than as
                        // text beside it (#389).
                        cancelToolTip: root.controller.backingUp === true ? "Stops after the current file." : ""
                    }

                    Button {
                        objectName: "playWhileYouWaitButton"
                        visible: root.waitingForBackup && !gameLoader.active
                        flat: true
                        text: qsTr("Play while you wait")
                        onClicked: gameLoader.active = true
                    }

                    Label {
                        textFormat: Text.PlainText
                        visible: root.controller.busy !== true && root.controller.statusMessage.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.good
                        text: root.controller.statusMessage
                    }
                }
            }

            // ---- Archive health ----
            PageSection {
                title: "Archive Health"
                Layout.fillWidth: true
                visible: root.hasBackup
                opacity: root.controller.busy === true ? 0.5 : 1.0
                RowLayout {
                    anchors.fill: parent
                    spacing: 12
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            textFormat: Text.PlainText
                            objectName: "deadSpaceLabel"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            // Dead space, not a promise: what compacting frees
                            // exactly is in the compact dialog, and can differ
                            // by a few bytes per entry that moves across 4 GiB.
                            text: root.dead.deadBytes > 0
                                ? Theme.humanBytes(root.dead.deadBytes) + " unused (" + Math.round((root.dead.ratio || 0) * 100)
                                  + "% of " + Theme.humanBytes(root.dead.archiveBytes) + ")"
                                  + (root.dead.suggested ? ", worth compacting." : ", not worth compacting yet.")
                                : "No wasted space."
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "compactRefusalLabel"
                            visible: root.dead.deadBytes > 0 && root.compactRefusal.length > 0
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.warnIcon
                            text: root.compactRefusal
                        }
                    }
                    Button {
                        objectName: "verifyButton"
                        text: "Verify Backup"
                        enabled: root.controller.busy !== true && root.controller.pendingCancelDecision !== true
                        // The name first, as for Back Up Now (#536, #649):
                        // Verify reads the backup the field names.
                        onClicked: {
                            root.controller.backupName = backupNameField.text;
                            root.controller.verify();
                        }
                    }
                    Button {
                        objectName: "compactButton"
                        text: "Compact…"
                        visible: root.dead.deadBytes > 0
                        enabled: root.controller.busy !== true && root.controller.pendingCancelDecision !== true
                                 && root.compactRefusal.length === 0
                        onClicked: {
                            const preflight = root.controller.compactionPreflight();
                            if ((preflight.refused || "").length > 0) {
                                // Since the page looked; the error says why.
                                root.controller.refresh();
                                return;
                            }
                            compactDialog.preflight = preflight;
                            compactDialog.open();
                        }
                    }
                }
            }

            // ---- Restore ----
            PageSection {
                objectName: "restoreSection"
                title: "Restore Onto " + root.stickLabel
                Layout.fillWidth: true
                opacity: root.hasBackup && root.controller.busy !== true ? 1.0 : 0.55
                RowLayout {
                    anchors.fill: parent
                    spacing: 12
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: root.hasBackup
                                ? "Puts this backup back onto the stick. Files on the stick that aren't in the backup are kept unless you choose an exact restore."
                                : "Nothing to restore yet. Make a backup first."
                        }
                    }
                    Button {
                        objectName: "restoreButton"
                        text: "Restore Onto Stick…"
                        enabled: root.hasBackup && root.controller.busy !== true && root.controller.pendingCancelDecision !== true
                        onClicked: root.restoreRequested(root.stickLabel, root.controller.stickRoot, root.controller.archivePath)
                    }
                }
            }
        }
    }
}
