// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// "Create Backup USB Stick from X": copies the library on
// one mounted stick onto another. Also "Update TARGET from X" when the
// target already holds an older copy of the same library. Two stages on
// one worker, both of them the trusted paths that already exist: an
// incremental full backup of the source into its own archive, then a
// restore of that archive onto the target. Pushed from the stick list,
// which knows both sticks and passes them in.
Page {
    id: root
    required property var controller
    property var appSettingsController: null
    // From the rekordbox guard: names the DJ software running on this
    // machine, or "". The controller's own preview reports the same.
    property string conflictingSoftware: ""
    property string sourceLabel: ""
    property string sourceRekordboxPath: ""
    property string sourceEnginePath: ""
    property string targetMountPoint: ""
    property string targetLabel: ""
    // The stick list's own knowledge, before the preview arrives: an
    // update (target holds a library) defaults to an exact copy so that
    // tracks removed on the source disappear here too; a fresh backup
    // stick keeps whatever unrelated files it had.
    property bool targetHasLibrary: false
    // The target is not reported as removable media (see FixedDriveCheck):
    // the user confirms it is a stick, and types its name, first.
    property bool targetReportedFixed: false

    readonly property var preview: controller.preview || ({})
    readonly property var result: controller.result || ({})
    readonly property string blockedBy: root.conflictingSoftware.length > 0 ? root.conflictingSoftware : (controller.blockedBy || "")
    readonly property bool targetHoldsLibrary: root.preview.targetHasEngineLibrary === true || root.targetHasLibrary
    readonly property string targetName: root.targetLabel.length > 0 ? root.targetLabel : "(untitled)"
    readonly property bool isUpdate: root.targetHoldsLibrary
    // Whether an exact clone removes anything is decided only once its
    // backup has run: one that could not read the whole stick removes
    // nothing (extrasStayReason()), so the page promises it on that
    // condition.
    readonly property string ifBackupComplete: ", if the backup reads all of " + root.sourceLabel
    readonly property bool needsTypedConfirmation: root.targetHoldsLibrary || exactCheckBox.checked
        || (root.preview.restoreKnown === true && (root.preview.restoreExtras || 0) > 0)
        || root.targetReportedFixed
    readonly property bool canStart: root.preview.ready === true && root.controller.busy !== true && root.blockedBy.length === 0
        && root.preview.enoughTargetSpace !== false && root.preview.enoughBackupSpace !== false

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    function phaseLabel(phase) {
        switch (phase) {
        case "scanning": return "Scanning " + root.sourceLabel;
        case "reading": return "Reading files";
        case "database": return "Capturing the database";
        case "writing": return root.controller.stage === "backup" ? "Writing the backup" : "Writing files";
        case "verifying": return "Verifying the backup";
        case "analyzing": return "Comparing with " + root.targetName;
        case "comparing": return "Reading existing files";
        case "removing": return "Removing extras";
        case "flushing": return "Writing out to the drive";
        case "checking": return "Checking the library";
        default: return "Working";
        }
    }

    Component.onCompleted: {
        exactCheckBox.checked = root.targetHasLibrary;
        root.controller.configure(root.sourceLabel, root.sourceRekordboxPath, root.sourceEnginePath,
            root.targetMountPoint, root.targetLabel,
            root.appSettingsController ? root.appSettingsController.stickBackupDirectory : "");
    }

    MessagePopup { id: messagePopup }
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
    // A clone that leaves a sentence to read after the counts (covers that
    // now name another drive, #316) is titled, so it stays a dialog; a
    // plain "done" is a toast.
    function feedbackTitle(isError) {
        const links = root.controller.result ? root.controller.result.coverLinks : "";
        return !isError && ((links && links.length > 0) || ((root.controller.result || {}).keptExtras || []).length > 0
                             || root.feedbackWarns(isError)) ? qsTr("Cloned") : "";
    }
    // Files the target did not give back: it may be failing (#373).
    function feedbackWarns(isError) {
        return !isError && (root.controller.result || {}).filesUnreadable > 0;
    }
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: ("objectName" in root.controller) ? root.controller : null
        ignoreUnknownSignals: true
        function onLockRefused(holder, libraryId) {
            lockedDialog.openFor(libraryId, holder);
        }
        function onActionFeedback(message, isError) {
            messagePopup.show(message, isError, root.feedbackTitle(isError), root.feedbackWarns(isError));
        }
        function onHalfRestoredSource(info) {
            halfRestoredDialog.info = info;
            halfRestoredDialog.open();
        }
    }

    // A restore did not finish on the source (#232). Cancel is the default:
    // the copy would update the source's backup from the half-restored
    // stick and give the new stick the half library.
    SeabassDialog {
        id: halfRestoredDialog
        objectName: "halfRestoredDialog"
        property var info: ({})
        severity: SeabassDialog.Question
        closePolicy: Popup.NoAutoClose
        title: root.sourceLabel + " is only partly restored"
        headline: halfRestoredDialog.info.unknown === true
            ? "Seabass could not read its note of unfinished restores, so " + root.sourceLabel
              + " may be only partly restored. Copy it anyway?"
            : halfRestoredDialog.info.sameBackup === true
                ? "A restore from this backup did not finish on " + root.sourceLabel + ". The copy would replace "
                  + "the backup's good copy with the half-restored stick."
                : "A restore from \"" + (halfRestoredDialog.info.backupName || "") + "\" did not finish on "
                  + root.sourceLabel + ". Copy it anyway?"
        detailText: "Restore " + root.sourceLabel + " again to finish it, then copy it."
        Component.onCompleted: halfRestoredDialog.markFooterDefault(halfRestoredCancelButton)
        onOpened: {
            halfRestoredDialog.markFooterDefault(halfRestoredCancelButton);
            Qt.callLater(halfRestoredDialog.focusDefaultFooterButton);
        }
        footer: DialogButtonBox {
            Button {
                id: halfRestoredCancelButton
                objectName: "halfRestoredCancelButton"
                text: "Cancel"
                focus: true
                onActiveFocusChanged: if (activeFocus) halfRestoredDialog.selectFooterButton(halfRestoredCancelButton)
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
                onClicked: halfRestoredDialog.close()
            }
            Button {
                // Never the default and never focused.
                objectName: "halfRestoredCopyAnywayButton"
                text: "Copy Anyway"
                focusPolicy: Qt.NoFocus
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    halfRestoredDialog.close();
                    root.controller.startAnyway(exactCheckBox.checked);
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
                title: root.isUpdate ? "Update " + root.targetName + " from " + root.sourceLabel
                                     : "Create Backup USB Stick from " + root.sourceLabel
                // Not while busy: the preview reads both sticks, and is let go of
                // when one of them never answers (#637).
                backEnabled: root.controller.cloning !== true
                backDisabledTooltip: "Wait for the copy to finish (or cancel it) before leaving this page"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator { running: root.controller.previewing === true; visible: running; implicitWidth: 20; implicitHeight: 20 }
        }
    }

    TypedConfirmDialog {
        id: confirmDialog
        objectName: "confirmDialog"
        title: (root.isUpdate ? "Update " : "Write onto ") + root.targetName + "?"
        confirmTarget: root.targetName
        needsTypedConfirmation: root.needsTypedConfirmation
        needsDriveCheck: root.targetReportedFixed
        driveName: root.targetName
        acceptText: root.isUpdate ? "Update Stick" : "Create Backup Stick"
        acceptObjectName: "cloneAcceptButton"
        warningTitle: exactCheckBox.checked
            ? "This overwrites files on " + root.targetName + " and removes everything " + root.sourceLabel + " doesn't have"
                + root.ifBackupComplete + "."
            : (root.targetHoldsLibrary ? "This overwrites files on a drive that already holds a DJ library."
                                       : "This overwrites files on " + root.targetName + ".")
        warningText: (root.preview.restoreKnown === true
                ? root.plural(root.preview.restoreFilesToWrite || 0, "file will be written", "files will be written")
                : "Everything " + root.sourceLabel + " holds will be written")
            + (exactCheckBox.checked && (root.preview.restoreExtras || 0) > 0
                ? " and " + root.plural(root.preview.restoreExtras, "file or folder", "files or folders")
                    + " not on " + root.sourceLabel + " removed" + root.ifBackupComplete + "." : ".")
            + " Files on " + root.targetName + " are not backed up first."
        // What it says would be removed is what is confirmed (#631).
        onAboutToShow: {
            if (root.controller.confirming) {
                root.controller.confirming();
            }
        }
        onAccepted: root.controller.start(exactCheckBox.checked)

        GridLayout {
            Layout.fillWidth: true
            columns: 2
            columnSpacing: 12
            rowSpacing: 4
            Label { textFormat: Text.PlainText; text: "From"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; Layout.fillWidth: true; elide: Text.ElideMiddle; font.family: Theme.dataFamily; text: root.sourceLabel + "  ·  " + root.controller.sourceRoot }
            Label { textFormat: Text.PlainText; text: "To"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; Layout.fillWidth: true; elide: Text.ElideMiddle; font.family: Theme.dataFamily; text: root.targetName + "  ·  " + root.controller.targetRoot }
            Label { textFormat: Text.PlainText; text: "Via"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; Layout.fillWidth: true; elide: Text.ElideMiddle; font.family: Theme.dataFamily; text: root.controller.archivePath }
            Label { textFormat: Text.PlainText; text: "Mode"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; text: exactCheckBox.checked ? "Exact copy" : "Overlay (keeps other files)" }
        }
    }

    PageScrollView {
        anchors.fill: parent
        anchors.margins: 16

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: "Seabass first brings " + root.sourceLabel + "'s full stick backup up to date on this computer, "
                    + "then writes that backup onto " + root.targetName + ". The backup stays on disk afterwards. "
                    + "Nothing on " + root.sourceLabel + " is changed."
            }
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
                    text: root.blockedBy + " appears to be running: copying is refused until it's closed, so the "
                        + "database can't change while it's being read."
                }
            }
            StickWriteWarning {
                objectName: "cloneStickWarning"
                visible: root.controller.cloning === true
                text: root.controller.stage === "restore"
                    ? "Writing " + root.targetName + ". Do not remove either stick until this finishes."
                        + (root.controller.comparesAfterACut === true
                           ? (root.controller.comparesForThePlace === true
                               ? " The last restore or copy onto a USB Stick in this place did not finish" : " The last restore or copy onto it did not finish")
                             + ", so every file already there is compared "
                             + "first. That can take a while, and is only done until a copy is complete." : "")
                    : "Reading " + root.sourceLabel + ". Do not remove either stick until this finishes."
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                visible: root.controller.errorMessage.length > 0 && root.result.status === undefined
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
                    text: "The USB Stick is back and checked. Carry on plans the copy again from what is on "
                        + "the sticks now; nothing is copied until you start it."
                }
                Button {
                    objectName: "carryOnButton"
                    text: "Carry On"
                    onClicked: root.controller.carryOn()
                }
            }

            // ---- From / To ----
            PageSection {
                title: "Sticks"
                Layout.fillWidth: true
                RowLayout {
                    anchors.fill: parent
                    spacing: 16
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label { textFormat: Text.PlainText; text: "From"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Subtitle { text: root.sourceLabel; color: Theme.text }
                        Label { textFormat: Text.PlainText; Layout.fillWidth: true; elide: Text.ElideMiddle; font.family: Theme.dataFamily; font.pointSize: Theme.fontSmall; color: Theme.textMuted; text: root.controller.sourceRoot || "" }
                        Label {
                            textFormat: Text.PlainText
                            visible: root.preview.sourceBytes !== undefined
                            font.family: Theme.dataFamily
                            text: Theme.humanBytes(root.preview.sourceBytes || 0) + " on the stick"
                        }
                    }
                    SeabassIcon { iconName: "go-next"; size: Theme.iconSizeSmall; color: Theme.textMuted }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label { textFormat: Text.PlainText; text: "To"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Subtitle { text: root.targetName; color: Theme.text }
                        Label { textFormat: Text.PlainText; Layout.fillWidth: true; elide: Text.ElideMiddle; font.family: Theme.dataFamily; font.pointSize: Theme.fontSmall; color: Theme.textMuted; text: root.controller.targetRoot || "" }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "targetStateLabel"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: root.preview.enoughTargetSpace === false ? Theme.danger : Theme.text
                            text: (root.preview.targetFreeBytes !== undefined ? Theme.humanBytes(root.preview.targetFreeBytes) + " free · " : "")
                                + (root.targetHoldsLibrary ? "holds a library that will be updated" : "no library yet")
                        }
                    }
                }
            }

            // ---- Plan ----
            PageSection {
                title: "What will happen"
                Layout.fillWidth: true
                visible: root.preview.ready === true
                GridLayout {
                    anchors.fill: parent
                    columns: 2
                    columnSpacing: 16
                    rowSpacing: 6
                    Label { textFormat: Text.PlainText; text: "1. Backup step"; color: Theme.textMuted; font.pointSize: Theme.fontSmall; Layout.alignment: Qt.AlignTop }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            textFormat: Text.PlainText
                            objectName: "backupStepLabel"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            text: root.preview.archiveCurrent === true
                                ? root.sourceLabel + "'s backup is up to date: nothing to read."
                                : (root.preview.archiveExists === true
                                    ? "About " + Theme.humanBytes(root.preview.bytesToRead || 0) + " to read from " + root.sourceLabel
                                      + " (" + (root.preview.added || 0) + " added, " + (root.preview.changed || 0) + " changed, "
                                      + (root.preview.removed || 0) + " removed" + (root.preview.databaseChanged === true ? ", database changed" : "") + ")."
                                    : "First backup of " + root.sourceLabel + ": reads everything, " + Theme.humanBytes(root.preview.sourceBytes || 0) + ".")
                        }
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            elide: Text.ElideMiddle
                            font.family: Theme.dataFamily
                            font.pointSize: Theme.fontSmall
                            color: root.preview.enoughBackupSpace === false ? Theme.danger : Theme.textMuted
                            text: (root.controller.archivePath || "") + "  ·  " + Theme.humanBytes(root.preview.backupFreeBytes || 0) + " free there"
                                + (root.preview.enoughBackupSpace === false ? ": not enough" : "")
                        }
                    }
                    Label { textFormat: Text.PlainText; text: "2. Copy step"; color: Theme.textMuted; font.pointSize: Theme.fontSmall; Layout.alignment: Qt.AlignTop }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            textFormat: Text.PlainText
                            objectName: "copyStepLabel"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: root.preview.enoughTargetSpace === false ? Theme.danger : Theme.text
                            text: (root.preview.restoreKnown === true
                                    ? root.plural(root.preview.restoreFilesToWrite || 0, "file", "files") + ", about " + Theme.humanBytes(root.preview.bytesToTarget || 0)
                                    : "About " + Theme.humanBytes(root.preview.bytesToTarget || 0))
                                + " onto " + root.targetName + "; " + (root.preview.targetFreeBytes === undefined
                                    ? "its free space could not be measured."
                                    : Theme.humanBytes(root.preview.targetFreeBytes) + " free"
                                      + (root.preview.enoughTargetSpace === false ? ": not enough space." : "."))
                        }
                        SeabassCheckBox {
                            id: exactCheckBox
                            objectName: "exactCheckBox"
                            text: "Exact copy: also remove files on " + root.targetName + " that " + root.sourceLabel + " doesn't have"
                                + ((root.preview.restoreExtras || 0) > 0
                                    ? " (" + root.preview.restoreExtras + " now)" : "")
                            enabled: root.controller.busy !== true
                        }
                    }
                }
            }

            // ---- Progress ----
            ColumnLayout {
                Layout.fillWidth: true
                visible: root.controller.cloning === true
                spacing: 6
                RowLayout {
                    objectName: "stageStrip"
                    spacing: 8
                    Repeater {
                        model: [{id: "backup", text: "1  Back up " + root.sourceLabel}, {id: "restore", text: "2  Write " + root.targetName}]
                        delegate: Rectangle {
                            required property var modelData
                            readonly property bool current: modelData.id === root.controller.stage
                            readonly property bool done: modelData.id === "backup" && root.controller.stage === "restore"
                            objectName: "stageChip-" + modelData.id
                            radius: 3
                            color: current ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.15) : "transparent"
                            border.color: current ? Theme.accent : Theme.borderSubtle
                            id: stageChip
                            implicitWidth: stageRow.implicitWidth + 16
                            implicitHeight: stageRow.implicitHeight + 6
                            Row {
                                id: stageRow
                                anchors.centerIn: parent
                                spacing: 4
                                SeabassIcon {
                                    visible: stageChip.done
                                    iconName: "checkmark"
                                    size: stageText.implicitHeight
                                    color: Theme.good
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    id: stageText
                                    text: stageChip.modelData.text
                                    color: stageChip.current ? Theme.accent : (stageChip.done ? Theme.good : Theme.textMuted)
                                    font.bold: stageChip.current
                                }
                            }
                        }
                    }
                }
                TransferProgressFrame {
                    Layout.fillWidth: true
                    phases: root.controller.stage === "restore"
                        ? (exactCheckBox.checked ? ["analyzing", "comparing", "writing", "removing", "flushing", "checking"]
                                                   : ["analyzing", "comparing", "writing", "flushing", "checking"])
                        : ["scanning", "reading", "database", "writing", "verifying"]
                    // Reading (backup) and writing (restore) have byte
                    // totals; the other phases sweep.
                    determinatePhases: root.controller.stage === "restore" ? ["comparing", "writing"] : ["reading"]
                    phase: root.controller.phase
                    phaseLabel: root.phaseLabel
                    filesDone: root.controller.filesDone
                    filesTotal: root.controller.filesTotal
                    bytesDone: root.controller.bytesDone
                    bytesTotal: root.controller.bytesTotal
                    bytesPerSecond: root.controller.bytesPerSecond
                    etaSeconds: root.controller.etaSeconds
                    waiting: root.controller.waiting
                    workFraction: root.controller.progressFraction
                    currentFile: root.controller.currentFile
                    cancelButtonObjectName: "cancelCloneButton"
                    onCancelRequested: root.controller.cancel()
                }
            }

            // ---- Result ----
            Label {
                textFormat: Text.PlainText
                objectName: "backupOutcomeLabel"
                Layout.fillWidth: true
                visible: root.result.status !== undefined
                wrapMode: Text.WordWrap
                color: root.result.restoreStarted === true ? Theme.textMuted : Theme.danger
                text: root.result.backupSkipped === true
                    ? "Backup step: " + root.sourceLabel + "'s backup was already up to date."
                    : "Backup step: " + root.result.backupStatus + ", " + Theme.humanBytes(root.result.backupBytesRead || 0) + " read from " + root.sourceLabel + "."
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                visible: root.result.status !== undefined && root.result.restoreStarted !== true
                wrapMode: Text.WordWrap
                color: root.result.status === "cancelled" ? Theme.textMuted : Theme.danger
                text: root.controller.errorMessage.length > 0 ? root.controller.errorMessage : (root.result.message || "")
            }
            TransferResultFrame {
                Layout.fillWidth: true
                result: root.result
                errorMessage: root.controller.errorMessage
                statusMessage: root.controller.statusMessage
                busy: root.controller.busy === true
                startOverTooltip: "Clear this report. Files already on " + root.targetName + " are kept and skipped next time."
                onStartOverRequested: {
                    if (root.controller.clearResult) root.controller.clearResult();
                    root.controller.refresh();
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                Button {
                    objectName: "openConfirmButton"
                    text: (root.isUpdate ? "Update " + root.targetName : "Create Backup Stick") + "…"
                    highlighted: true
                    enabled: root.canStart
                    onClicked: confirmDialog.open()
                }
            }
        }
    }
}
