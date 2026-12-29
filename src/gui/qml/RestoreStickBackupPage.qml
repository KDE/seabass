// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import SeabassGui

// Top-level "Restore a Stick Backup". Lives next to Format
// USB Stick rather than under a stick, because the disaster case is a
// lost or dead stick and a fresh blank one -- which the per-stick card
// grid structurally never shows. The per-stick backup page pushes this
// same page with the drive and archive preselected.
Page {
    id: root
    required property var controller
    // For the archive picker's starting folder. Passed in rather than
    // reached for through the controller: "file://" + path is malformed
    // on Windows, and AppSettingsController already exposes the one
    // converter (gui/local_file_url.hpp) every other page uses.
    required property var appSettingsController
    property string preselectedMountPoint: ""
    // A target that is not mounted yet (a stick fresh out of Format USB
    // Stick): mounted here on open, then selected via onDriveMounted.
    property string preselectedDevicePath: ""
    property string preselectedArchivePath: ""
    property string preselectedLabel: ""
    // For the breadcrumb only, and deliberately not preselectedLabel:
    // that names the stick a backup came from, which Manage Backups opened
    // from Home hands over without there being any stick this page was
    // opened for. Empty on Home's general restore card; the stick, from
    // the stick's own row or pages; hubLabel is the page it was opened
    // from when that is not Home (Backups, Full Stick Backup, Manage
    // Backups).
    property string stickLabel: ""
    property string hubLabel: ""
    // Home's backup advisor (Main.qml), for what it says of the drive
    // chosen below: that its library has changed since its last full
    // backup, which a restore would throw away. Null in a test that has
    // none.
    property var backupAdvisor: null
    signal formatUsbRequested()
    // Same signature as StickListPage's own -- see TransferResultFrame's
    // repairLibraryRequested for why the result report offers this.
    signal libraryHealthRequested(string stickLabel, string rekordboxPath, string enginePath)

    readonly property var disks: controller.disks || []
    readonly property var info: controller.archiveInfo || ({})
    readonly property var preview: controller.preview || ({})
    readonly property var result: controller.result || ({})
    readonly property var knownBackups: controller.knownBackups || []
    // A file picked by hand (or preselected by the per-stick page) that is
    // not in the backup folder still needs a row that shows it as chosen.
    readonly property bool archiveIsCustom: (controller.archivePath || "").length > 0
        && !root.knownBackups.some(function(b) { return b.archivePath === controller.archivePath; })
    // The chosen backup's file, and the title the list above gives it.
    // The file name in full (with .zip) wherever the page says what a
    // restore is made from: that is the thing on disk to look for.
    readonly property string chosenFileName: String(controller.archivePath || "").split(/[\\/]/).pop()
    readonly property string chosenTitle: Theme.backupTitle(root.chosenFileName)
    property int selectedIndex: -1
    // The drive chosen, by what it is (mount point and device) plus how
    // the list described it then, or null. selectedIndex is only where it
    // sits in the list right now: every refresh finds it again by this,
    // and a refresh can list the same drives in another order.
    property var chosenDrive: null
    // The chosen drive left the list. Nothing is selected in its place,
    // and the form says so until the user picks a drive.
    property bool chosenDriveGone: false
    // A drive has been selected at some point, by the user or by default.
    // Until then a refresh may pick the default drive; after it, only the
    // user picks one.
    property bool driveEverChosen: false
    // Close asks for a fresh preview of the kept drive even if the
    // refresh finds it unchanged: a restore has just written to it.
    property bool freshPreviewWanted: false
    readonly property var selectedDisk: root.driveAt(root.selectedIndex)
    // For what runs while the list changes: selectedDisk may still be the
    // drive as the list before had it, where the row's number is the same.
    function driveAt(index) {
        return index >= 0 && index < root.disks.length ? root.disks[index] : null;
    }
    property bool exact: false
    // Why an exact restore from this backup removes nothing (a backup that
    // did not read the whole stick); empty when it removes what the backup
    // does not hold.
    readonly property string extrasStay: root.preview.extrasStay || ""
    readonly property bool removesExtras: root.exact && root.extrasStay.length === 0
    // Read and compare even the files whose size and time match the backup
    // (#407). The restore does this by itself after read errors on the stick.
    property bool checkEveryFile: false
    // The advisor's word on the chosen drive, as the home screen's Full
    // Stick Backup card has it; null when it has none (yet).
    readonly property var targetAdvice: root.backupAdvisor && root.backupAdvisor.advice && root.selectedDisk
        && root.selectedDisk.mountPoint ? (root.backupAdvisor.advice[root.selectedDisk.mountPoint] || null) : null
    // After a restore here the stick holds the backup, and the advisor's
    // last word was about what the restore replaced: not one to warn with
    // while it reads the drive again. Before a restore its last word
    // stands, read again or not.
    readonly property bool targetAdvicePending: root.backupAdvisor && root.backupAdvisor.pending && root.selectedDisk
        && root.selectedDisk.mountPoint ? root.backupAdvisor.pending.indexOf(root.selectedDisk.mountPoint) >= 0 : false
    readonly property bool targetChangedSinceBackup: root.targetAdvice !== null && root.targetAdvice.state === "outdated"
        && !(root.restoreStarted && root.targetAdvicePending)
    readonly property bool archiveReady: root.info.label !== undefined && (!root.info.error || root.info.error.length === 0)
    // A drive not reported as removable media is asked about first (see
    // FixedDriveCheck), and its name is always typed: it may hold more
    // than a DJ library, and nothing tells which.
    readonly property bool driveReportedFixed: root.selectedDisk !== null && root.selectedDisk.reportedFixed === true
    readonly property bool needsTypedConfirmation: root.selectedDisk !== null
        && (root.selectedDisk.hasDjLibrary === true || root.exact || root.preview.extras > 0 || root.driveReportedFixed)
    readonly property bool canRestore: root.archiveReady && root.selectedDisk !== null && root.selectedDisk.usable === true
        && root.preview.filesToWrite !== undefined && root.preview.enoughFreeSpace !== false && root.controller.busy !== true
        && root.otherJobRefusal.length === 0
    // Another restore or a backup runs, of any stick: one at a time
    // (#342). Or an import writes to the chosen drive, or a copy runs
    // from a stick this restore touches (copyRefusal). The sentence the
    // code refuses with, shown by the button.
    property var stickJobs: StickJobs
    // This page shows its job itself: the bar at the foot of the window
    // leaves it out while the page is in front.
    readonly property bool showsStickJob: true
    readonly property string otherJobRefusal: !root.stickJobs ? ""
        : (root.stickJobs.startRefusal || (root.stickJobs.importing && root.selectedDisk
            ? root.stickJobs.importRefusal("restore", root.selectedDisk.mountPoint || "") : "")
           || root.copyRefusal)
    // A Clone or an Update copies from a stick this restore touches: the
    // stick restored to, the one the backup lies on, or the one it is a
    // backup of; or a save copies tracks from the stick restored to (#342).
    readonly property string copyRefusal: {
        if (!root.controller || typeof root.controller.copyRefusal !== "function") {
            return "";
        }
        // Read again when a write comes or goes, or another backup is chosen.
        const writes = EditSessionRegistry.writesRunning;
        const archive = root.controller.archiveInfo;
        if (writes < 0 || !archive) {
            return "";
        }
        return root.controller.copyRefusal(root.selectedDisk ? (root.selectedDisk.mountPoint || "") : "");
    }
    // Opened again on a restore that went on without its page, or that
    // ended meanwhile (#342): the same controller, which is not set up
    // afresh from the preselection.
    property bool resumed: false

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    function pickDefaultDrive() {
        if (root.preselectedMountPoint.length > 0) {
            for (var i = 0; i < root.disks.length; ++i) {
                if (root.disks[i].mountPoint === root.preselectedMountPoint) return i;
            }
        }
        for (var j = 0; j < root.disks.length; ++j) {
            if (root.disks[j].usable === true) return j;
        }
        return -1;
    }

    // Where `disk` is in the current list, by mount point and device
    // together, or -1 when it is no longer there. A row number is not an
    // identity: a refresh can list the same drives in another order.
    function indexOfDrive(disk) {
        if (!disk || !disk.mountPoint) return -1;
        for (let i = 0; i < root.disks.length; ++i) {
            if (root.disks[i].mountPoint === disk.mountPoint && root.disks[i].devicePath === disk.devicePath) return i;
        }
        return -1;
    }

    // How the list describes a drive, comparable across refreshes: keys
    // sorted, because a map that went through C++ comes back in another
    // key order than the one it went in with. Whether it answers right now
    // is no change of the drive.
    function driveSnapshot(disk) {
        return Object.keys(disk).filter((key) => key !== "silent" && key !== "usable").sort().map(function(key) {
            return key + "=" + JSON.stringify(disk[key]);
        }).join("\n");
    }

    // Selects the drive at `index`, or none with -1. Only a drive
    // actually selected answers "the drive you chose is gone": selecting
    // none leaves that note (and the rule that no drive is picked for the
    // user any more) as it was.
    function applySelection(index) {
        root.selectedIndex = index;
        const disk = root.driveAt(index);
        root.chosenDrive = disk === null ? null
            : {mountPoint: disk.mountPoint, devicePath: disk.devicePath,
               // None of a drive that does not answer: compared when it does.
               snapshot: disk.silent === true ? "" : root.driveSnapshot(disk)};
        if (disk !== null) {
            root.chosenDriveGone = false;
            root.driveEverChosen = true;
        }
        root.analyzeSelectedDrive();
    }

    // A restore of the selected stick that did not finish (#232): its record, or an empty map.
    // Re-read when the record changes or another drive is selected.
    readonly property var unfinishedRestore: root.unfinishedRestoreOf(root.selectedDisk)
    function unfinishedRestoreOf(disk) {
        if (root.controller.unfinishedRevision < 0 || !root.controller.unfinishedRestoreFor || disk === null
                || disk.usable !== true) {
            return ({});
        }
        return root.controller.unfinishedRestoreFor(disk.mountPoint) || ({});
    }
    // The note is for a restore of an earlier run: Carry On speaks for this one.
    readonly property bool showUnfinishedNote: (root.unfinishedRestore.found === true
                                                || root.unfinishedRestore.unknown === true)
        && root.controller.restoring !== true && root.controller.canCarryOn !== true
        && root.controller.waitingForStick !== true
    readonly property string unfinishedNoteText: {
        const r = root.unfinishedRestore;
        if (r.unknown === true) {
            return "Seabass cannot read its list of unfinished restores, so it cannot tell whether this stick was "
                + "fully restored.";
        }
        if (r.found !== true) {
            return "";
        }
        const when = root.friendlyTimestamp(r.stoppedUtc || r.startedUtc);
        const missed = r.filesMissed === 1 ? "1 file" : r.filesMissed > 1 ? r.filesMissed + " files" : "some files";
        let text = "A restore of this stick from " + r.backupName
            + (r.endedWithProblems === true ? " ended with problems" : " did not finish")
            + (when.length > 0 ? " (" + when + ")" : "")
            + (r.endedWithProblems === true ? ": " + missed + " could not be put back, so it" : ", so it")
            + " holds only part of that backup. ";
        if (r.archiveFound !== true) {
            text += "That backup is no longer where it was: choose it below to restore it again.";
        } else if (r.archiveChanged === true) {
            text += "That backup has changed since. Restoring it again puts the changed backup on the stick.";
        } else {
            text += "That backup is chosen below: restore it again to finish.";
        }
        if (r.notAllTaken === true) {
            // Until then the computer's memory answers for it (#532).
            text += " Unplug the stick and plug it in again first.";
        }
        return text;
    }
    // The drive the backup of its unfinished restore was chosen for, once, so a backup the user
    // picks afterwards is not taken back.
    property string unfinishedPreselectedFor: ""
    function preselectUnfinishedArchive(disk) {
        const r = root.unfinishedRestoreOf(disk);
        if (r.found !== true || r.archiveFound !== true || root.preselectedArchivePath.length > 0
                || root.unfinishedPreselectedFor === disk.mountPoint) {
            return;
        }
        root.unfinishedPreselectedFor = disk.mountPoint;
        root.controller.archivePath = r.archivePath;
    }

    // Compares the backup with the selected drive, or drops the preview
    // when there is no usable drive to compare it with.
    function analyzeSelectedDrive() {
        if (!root.controller.analyze) return;
        const disk = root.driveAt(root.selectedIndex);
        const usable = disk !== null && disk.usable === true;
        if (usable) {
            root.preselectUnfinishedArchive(disk);
        }
        root.controller.analyze(usable ? disk.mountPoint : "");
    }

    // Another backup is not another drive: the drive choice stays exactly
    // as it is, and a selected drive is compared with the new backup.
    function chooseArchive(path) {
        root.controller.archivePath = path;
        if (root.selectedDisk !== null) {
            root.analyzeSelectedDrive();
        }
    }

    function phaseLabel(phase) {
        switch (phase) {
        case "analyzing": return "Comparing with the drive";
        case "comparing": return "Reading existing files";
        case "writing": return "Restoring files";
        case "removing": return "Removing extras";
        case "flushing": return "Writing out to the drive";
        case "checking": return "Checking the library";
        default: return "Working";
        }
    }

    function statusLabel(status) {
        return status === "complete" ? "VERIFIED" : status === "update-unfinished" ? "NOT UP TO DATE" : "INCOMPLETE";
    }
    function statusTip(backup) {
        switch (backup.status) {
        case "complete": return "Every entry was verified when this backup was written.";
        case "update-unfinished": return Theme.unfinishedUpdateText(backup.libraryFrom);
        case "partial-conflict":
        case "partial-db-too-large": return Theme.libraryNotReadText(backup.status, backup.libraries);
        default: return "This backup is not complete; restoring gives you what it holds.";
        }
    }
    function statusColor(status) {
        return status === "complete" ? Theme.good : status === "update-unfinished" ? Theme.textMuted : Theme.warnIcon;
    }

    function friendlyTimestamp(iso) {
        if (!iso) return "";
        var d = new Date(iso);
        return isNaN(d.getTime()) ? iso : d.toLocaleString(Qt.locale(), "d MMM yyyy, HH:mm");
    }

    // `disks` usually resolves (and onDisksChanged picks the default
    // drive) before this runs; only re-analyze here when the archive to
    // restore from was changed by a preselection.
    Component.onCompleted: {
        if ("objectName" in root.controller && root.stickJobs && root.stickJobs.takeUnseen) {
            const unseen = root.stickJobs.takeUnseen(root.controller);
            root.resumed = root.controller.restoring === true || unseen.length > 0;
            for (const item of unseen) {
                messagePopup.show(item.message, item.isError, root.feedbackTitle(item.isError, item.title),
                                  !item.isError && (root.controller.result || {}).filesUnreadable > 0);
            }
            if (root.resumed) {
                root.restoreStarted = true;
                return;
            }
        }
        var archiveChanged = false;
        if (root.preselectedArchivePath.length > 0) {
            root.controller.archivePath = root.preselectedArchivePath;
            archiveChanged = true;
        } else if (root.preselectedLabel.length > 0 && root.controller.archivePathForLabel) {
            root.controller.archivePath = root.controller.archivePathForLabel(root.preselectedLabel);
            archiveChanged = true;
        } else if ((root.controller.archivePath || "").length === 0 && root.defaultArchivePath().length > 0) {
            root.controller.archivePath = root.defaultArchivePath();
            archiveChanged = true;
        }
        // The stick handed over by its device path first: another is not picked in its place.
        if (root.mountPreselectedDrive()) {
            return;
        }
        if (root.selectedIndex < 0 && !root.driveEverChosen) {
            root.applySelection(root.pickDefaultDrive());
        } else if (archiveChanged && root.selectedDisk !== null) {
            root.analyzeSelectedDrive();
        }
    }

    // The date of the library in a backup: after an unfinished update that is
    // older than the last attempt, or not known.
    function libraryDate(backup) {
        return root.friendlyTimestamp(backup.status === "update-unfinished" ? backup.libraryFrom : backup.createdAt);
    }
    function dateAndEntries(backup) {
        const date = root.libraryDate(backup);
        return (date.length > 0 ? date + " · " : "") + backup.entries + " entries";
    }
    readonly property string chosenArchiveText: {
        const date = root.libraryDate(root.info);
        return root.chosenFileName + (date.length > 0 ? "  ·  " + date : "");
    }

    // The newest readable backup, so a stick can be restored right away
    // without picking anything when nothing was preselected. One without its
    // catalog only when there is no other, as in adviseStickBackup().
    function defaultArchivePath() {
        let withoutCatalog = "";
        for (const backup of root.knownBackups) {
            if ((backup.error || "").length > 0) {
                continue;
            }
            if (backup.lacksCatalog !== true) {
                return backup.archivePath;
            }
            withoutCatalog = withoutCatalog || backup.archivePath;
        }
        return withoutCatalog;
    }

    // The list arrives in the background after the page opened (and this
    // also fires once during creation, before Component.onCompleted picks
    // the drive: only analyze when there already is one).
    onKnownBackupsChanged: {
        if ((root.controller.archivePath || "").length === 0 && root.defaultArchivePath().length > 0) {
            root.controller.archivePath = root.defaultArchivePath();
            if (root.selectedDisk !== null) {
                root.analyzeSelectedDrive();
            }
        }
    }

    // The stick handed over by its device path (a stick of Home's list that is not mounted, one fresh from
    // Format): mounted, or selected if it is mounted already. True when it is dealt with here, so the
    // default pick does not put another stick in its place. The drive list is made on a thread of its own
    // and is empty when the page opens, so this runs again with each list until the stick is in it, and
    // nothing is selected meanwhile (#285).
    property bool preselectDone: false
    // A mount asked for is running: no other drive is picked for the user until it has ended.
    property bool awaitingMount: false
    function mountPreselectedDrive() {
        if (root.preselectDone || root.preselectedMountPoint.length > 0 || root.preselectedDevicePath.length === 0
                || !root.controller.mount) {
            return false;
        }
        for (var i = 0; i < root.disks.length; ++i) {
            var disk = root.disks[i];
            if (disk.devicePath !== root.preselectedDevicePath) {
                continue;
            }
            if (disk.silent === true) {
                return true;  // with the list it answers in
            }
            // Opened for this stick: no other is ever picked for the user, whatever becomes of it (one
            // that cannot receive a restore stays unselected, its row says why).
            root.preselectDone = true;
            root.driveEverChosen = true;
            if (disk.mounted !== true && disk.hasNoFilesystem !== true) {
                root.awaitingMount = true;
                root.controller.mount(disk.devicePath);
            } else if (disk.usable === true) {
                root.applySelection(i);
            }
            return true;
        }
        return false;
    }
    // After every refresh of the drive list. The chosen drive is kept
    // wherever it is now, and analysed again only when the list describes
    // it differently (or Close asked); gone, nothing is selected, never
    // another drive, which a blank one would take without a typed
    // confirmation. While no drive has ever been selected, the default is
    // picked as when the page opened; once one has, only the user picks.
    function reconcileDriveChoice(forceAnalysis) {
        if (root.chosenDrive === null) {
            if (root.awaitingMount) {
                return;  // the stick asked for is being mounted: no other one in its place
            }
            if (!root.driveEverChosen) {
                root.applySelection(root.pickDefaultDrive());
            } else if (forceAnalysis && root.controller.analyze) {
                root.controller.analyze("");
            }
            return;
        }
        const index = root.indexOfDrive(root.chosenDrive);
        if (index < 0) {
            root.applySelection(-1);
            root.chosenDriveGone = true;
        } else if (root.disks[index].silent === true && !forceAnalysis) {
            root.selectedIndex = index;  // still there: nothing is dropped
        } else if (forceAnalysis || root.driveSnapshot(root.disks[index]) !== root.chosenDrive.snapshot) {
            root.applySelection(index);
        } else {
            root.selectedIndex = index;
        }
    }
    onDisksChanged: {
        // A resumed restore, or its report, stays as it is until closed.
        if (root.resumed) {
            return;
        }
        const force = root.freshPreviewWanted;
        root.freshPreviewWanted = false;
        if (root.mountPreselectedDrive()) {
            return;
        }
        root.reconcileDriveChoice(force);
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
    // A restore that leaves something to read after the counts (files held
    // back, covers that now name another drive, #316) is titled, so it
    // stays a dialog; a plain "restored" is a toast.
    function feedbackTitle(isError, title) {
        if (title && title.length > 0) {
            return title;
        }
        const result = root.controller.result || {};
        const toRead = (result.coverLinks && result.coverLinks.length > 0) || result.filesHeldBack > 0
            || result.filesUnreadable > 0;
        return !isError && toRead ? qsTr("Restored") : "";
    }
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: ("objectName" in root.controller) ? root.controller : null
        ignoreUnknownSignals: true
        function onLockRefused(holder, libraryId) {
            lockedDialog.openFor(libraryId, holder);
        }
        function onActionFeedback(message, isError, title) {
            if (isError) {
                root.awaitingMount = false;
            }
            messagePopup.show(message, isError, root.feedbackTitle(isError, title),
                              !isError && (root.controller.result || {}).filesUnreadable > 0);
        }
        function onPlayerChangedFiles(files) {
            playerChangedDialog.files = files;
            playerChangedDialog.open();
        }
        function onTargetChangedSinceAnalysis(targetRoot) {
            targetChangedDialog.targetRoot = targetRoot;
            targetChangedDialog.open();
        }
        function onConfirmAgain(targetRoot) {
            root.confirmAgain(targetRoot);
        }
        function onDriveMounted(mountPoint) {
            root.awaitingMount = false;
            for (var i = 0; i < root.disks.length; ++i) {
                if (root.disks[i].mountPoint === mountPoint && root.disks[i].usable === true) {
                    root.applySelection(i);
                    return;
                }
            }
        }
    }

    FileDialog {
        id: archiveDialog
        objectName: "archiveDialog"
        title: "Choose a Seabass stick backup"
        nameFilters: ["Stick backups (*.zip)", "All files (*)"]
        currentFolder: root.appSettingsController.toLocalFileUrl(root.controller.defaultBackupDirectory || "")
        onAccepted: root.chooseArchive(selectedFile.toString())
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
                title: "Restore a Stick Backup"
                // Always: the restore goes on without this page (#342).
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator { running: root.controller.analyzing === true; visible: running; implicitWidth: 20; implicitHeight: 20 }
        }
    }

    // The drive at the restore target is not the one the preview was
    // worked out for: swapped between the preview and the confirm. Nothing
    // has been written, and nothing is written from here: the drive that is
    // there now is looked at, and restored onto only once its own name and
    // numbers were confirmed (#631).
    MessageDialog {
        id: playerChangedDialog
        objectName: "playerChangedDialog"
        property var files: []
        severity: SeabassDialog.Warning
        destructive: true
        title: "A player changed the stick"
        // Some files and a count: hundreds of analysis files make no
        // readable dialog.
        readonly property int shown: 5
        headline: "These files changed on the USB Stick since the restore stopped: "
            + playerChangedDialog.files.slice(0, playerChangedDialog.shown).join(", ")
            + (playerChangedDialog.files.length > playerChangedDialog.shown
               ? ", and " + (playerChangedDialog.files.length - playerChangedDialog.shown) + " more" : "")
            + "."
        // No advice to back the stick up: that would most often update the
        // very backup being restored with a half-restored stick (#232).
        detailText: "Carrying on replaces them with the backup's, so what a player wrote there is lost."
        acceptText: "Carry On"
        rejectText: "Cancel"
        acceptObjectName: "carryOnAnywayButton"
        rejectObjectName: "cancelCarryOnButton"
        onAccepted: root.controller.carryOnAnyway()
    }

    MessageDialog {
        id: targetChangedDialog
        objectName: "targetChangedDialog"
        property string targetRoot: ""
        severity: SeabassDialog.Warning
        title: "This is not the drive you previewed"
        headline: "The drive at " + targetChangedDialog.targetRoot + " is not the one the restore was worked out "
            + "for. It may have been unplugged and another one put in its place."
        detailText: "Nothing has been written. Check which stick is plugged in, then let Seabass look at it. After "
            + "that, check the drive and the numbers on this page and restore again."
        acceptText: "Look Again"
        rejectText: "Cancel"
        acceptObjectName: "lookAgainButton"
        rejectObjectName: "cancelChangedTargetButton"
        onAccepted: root.controller.analyze(targetChangedDialog.targetRoot)
    }

    // Files came onto the drive after the number was confirmed, so nothing was
    // restored: asked again, with the number as it is now (#631).
    function confirmAgain(targetRoot) {
        if (root.selectedDisk === null || root.selectedDisk.mountPoint !== targetRoot) {
            return;
        }
        root.restoreStarted = false;
        confirmDialog.askedAgain = true;
        confirmDialog.open();
    }

    TypedConfirmDialog {
        id: confirmDialog
        objectName: "confirmDialog"
        property bool askedAgain: false
        onClosed: confirmDialog.askedAgain = false
        // What it says of the drive is what is confirmed (#631).
        onAboutToShow: {
            if (root.controller.confirming) {
                root.controller.confirming();
            }
        }
        title: "Restore onto " + (root.selectedDisk ? root.selectedDisk.label : "") + "?"
        confirmTarget: root.selectedDisk ? (root.selectedDisk.label.length > 0 ? root.selectedDisk.label : "(untitled)") : ""
        needsTypedConfirmation: root.needsTypedConfirmation
        needsDriveCheck: root.driveReportedFixed
        driveName: confirmDialog.confirmTarget
        acceptText: "Restore Drive"
        acceptObjectName: "restoreAcceptButton"
        warningTitle: root.removesExtras ? "This overwrites files and removes everything the backup doesn't contain."
                                 : (root.selectedDisk !== null && root.selectedDisk.hasDjLibrary === true
                                    ? "This overwrites files on a drive that already holds a DJ library."
                                    : "This overwrites files on the drive.")
        warningText: root.plural(root.preview.filesToWrite || 0, "file on ", "files on ") + confirmDialog.confirmTarget
            + " will be written from the backup"
            + (root.removesExtras
               ? " and " + root.plural(root.preview.extras || 0, "file or folder", "files or folders")
                 + " not in the backup removed."
               : (root.exact ? ". Nothing is removed." : "."))
            + " Audio files on the drive are not backed up first."
        onAccepted: {
            // Counted from the press, not from the controller's restoring
            // flag: a restore refused before it starts (the write hold,
            // a lock) never sets that flag, and its reason belongs on the
            // overlay too -- the form's own error line is out of view.
            // The target is looked up now, by the chosen drive's identity,
            // not taken from a row that may have changed hands since the
            // dialog opened: wherever the drive sits now, it is the one
            // the user confirmed. Gone, nothing is written, and the user
            // is told so rather than the confirmation just vanishing.
            const index = root.indexOfDrive(root.chosenDrive);
            if (index < 0) {
                if (root.chosenDrive !== null) {
                    root.applySelection(-1);
                }
                root.chosenDriveGone = true;
                messagePopup.show("The drive you chose was unplugged or mounted again before the restore started. Nothing was written. Choose a drive.", true);
                return;
            }
            root.selectedIndex = index;
            root.restoreStarted = true;
            root.reportDismissed = false;
            root.controller.restore(root.disks[index].mountPoint, root.exact, root.checkEveryFile);
        }

        SelectableText {
            objectName: "askedAgainNote"
            visible: confirmDialog.askedAgain
            Layout.fillWidth: true
            Layout.bottomMargin: 8
            wrapMode: TextEdit.WordWrap
            color: Theme.warnIcon
            text: "Nothing was restored yet: files were added to " + confirmDialog.confirmTarget
                + ", or changed there, after you confirmed. The number above is how it is now. If those files matter, "
                + "press Cancel and copy them somewhere else first."
        }
        // About the backup, so on an empty drive too, where the dialog has
        // no warning block. An emergency copy came off a filesystem the
        // kernel had already given up on: "restore" here means "salvage",
        // not "put it back".
        SelectableText {
            objectName: "confirmBackupWarning"
            visible: text.length > 0
            Layout.fillWidth: true
            Layout.bottomMargin: 8
            wrapMode: TextEdit.WordWrap
            color: Theme.warnIcon
            text: root.info.sourceReadOnly === true
                ? "This is an EMERGENCY COPY, taken off a stick whose filesystem was already damaged. It holds "
                  + "whatever could still be read off it: files may be missing, and files that are there may be "
                  + "damaged in ways nothing has checked. Restore it only if there is nothing better left."
                : root.archiveReady && root.statusLabel(root.info.status) === "INCOMPLETE"
                ? "This backup is not complete, so some files may be missing."
                : ""
        }
        GridLayout {
            Layout.fillWidth: true
            columns: 2
            columnSpacing: 12
            rowSpacing: 4
            Label { textFormat: Text.PlainText; text: "Drive"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; font.family: Theme.dataFamily; text: root.selectedDisk ? root.selectedDisk.mountPoint + "  ·  " + Theme.humanBytes(root.selectedDisk.capacityBytes) : "" }
            Label { textFormat: Text.PlainText; text: "From"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label {
                textFormat: Text.PlainText
                objectName: "confirmArchiveLabel"
                Layout.fillWidth: true
                elide: Text.ElideMiddle
                font.family: Theme.dataFamily
                text: root.chosenArchiveText
            }
            Label { textFormat: Text.PlainText; text: "Mode"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            Label { textFormat: Text.PlainText; text: root.exact ? "Exact restore" : "Overlay (keeps other files)" }
        }
    }

    // The backup folder is read in the background (every archive's
    // manifest); until it lands step 1 has nothing to offer, so the page
    // says so the way Match Duplicate Cues does. Covers the content only:
    // Back stays usable, and leaving mid-scan simply drops the listing.
    BusyOverlay {
        objectName: "scanOverlay"
        anchors.fill: parent
        busy: root.controller.listingBackups === true
        label: "Scanning existing backups..."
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
                text: "Puts a full stick backup onto a drive: a fresh stick after losing one, or the same stick after a bad "
                    + "night. Nothing is written until you confirm."
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                visible: root.controller.errorMessage.length > 0
                wrapMode: Text.WordWrap
                color: Theme.danger
                text: root.controller.errorMessage
            }
            // The drive did not answer, and picking it again changes nothing.
            Button {
                objectName: "tryAgainButton"
                visible: root.controller.canTryAgain === true
                enabled: root.controller.busy !== true
                text: "Try Again"
                onClicked: root.controller.tryAgain()
            }
            Label {
                textFormat: Text.PlainText
                objectName: "carryOnWaitingLabel"
                Layout.fillWidth: true
                visible: root.controller.waitingForStick === true
                wrapMode: Text.WordWrap
                text: root.controller.waitingText
            }
            RowLayout {
                objectName: "carryOnRow"
                Layout.fillWidth: true
                visible: root.controller.canCarryOn === true
                spacing: 8
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2
                    Label {
                        textFormat: Text.PlainText
                        objectName: "carryOnText"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: root.carryOnText
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "carryOnSubject"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.carryOnSubject
                    }
                }
                Button {
                    objectName: "carryOnButton"
                    text: "Carry On"
                    onClicked: root.controller.carryOn()
                }
            }
            ColumnLayout {
                objectName: "unfinishedNote"
                Layout.fillWidth: true
                visible: root.showUnfinishedNote
                spacing: 4
                Label {
                    textFormat: Text.PlainText
                    objectName: "unfinishedNoteText"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.warnIcon
                    text: root.unfinishedNoteText
                }
                // Also for a list that cannot be read: Back Up and Clone ask about this stick until
                // it is known again, and this is where the person says it is fine as it is.
                RowLayout {
                    Layout.fillWidth: true
                    visible: root.unfinishedRestore.found === true || root.unfinishedRestore.unknown === true
                    spacing: 8
                    Label {
                        textFormat: Text.PlainText
                        objectName: "leaveStickAsItIsText"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.unfinishedRestore.unknown === true
                            ? "If you know this stick is fine as it is, Seabass stops asking about it, also "
                              + "before a backup or a clone."
                            : "Or keep the stick as it is now: Seabass stops reminding you, and the files the "
                              + "restore did not put back stay missing."
                    }
                    Button {
                        objectName: "leaveStickAsItIsButton"
                        text: "Leave the Stick as It Is"
                        onClicked: root.controller.leaveStickAsItIs(root.selectedDisk.mountPoint)
                    }
                }
            }

            PageSection {
                title: "1. Choose a backup"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    Label {
                        textFormat: Text.PlainText
                        objectName: "knownBackupsLabel"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.knownBackups.length > 0
                            ? "Backups Seabass has made, newest first (" + root.controller.defaultBackupDirectory + ")."
                            : (root.controller.listingBackups === true
                               ? "Looking for backups…"
                               : "No backups found in " + root.controller.defaultBackupDirectory
                                 + ". Make one from a stick's Backups page, or choose a backup file below.")
                    }
                    ButtonGroup { id: backupGroup }
                    Repeater {
                        model: root.knownBackups
                        delegate: RadioButton {
                            // A screen reader ticks it as a click does (see SeabassCheckBox).
                            Accessible.onToggleAction: click()
                            Accessible.onPressAction: click()
                            id: backupRadio
                            objectName: "backupRadio"
                            required property var modelData
                            required property int index
                            readonly property bool unreadable: (modelData.error || "").length > 0
                            Layout.fillWidth: true
                            ButtonGroup.group: backupGroup
                            enabled: !unreadable && root.controller.busy !== true
                            checked: root.controller.archivePath === modelData.archivePath
                            // FluentWinUI3's RadioButton indicator is only
                            // pinned to the left when `text` is non-empty --
                            // left blank (as it was, since the visible
                            // label lives in contentItem below), the style
                            // centers the indicator in the middle of the
                            // row instead. Doubles as the accessible name,
                            // which a custom contentItem doesn't provide on
                            // its own.
                            text: Theme.backupTitle(modelData.fileName)
                            onToggled: if (checked) root.chooseArchive(modelData.archivePath)
                            // Layout.leftMargin on the first child, not
                            // x/width on the RowLayout: see FormatUsbPage.qml's
                            // drive rows for why (Control overwrites the
                            // contentItem's x/width on every relayout).
                            contentItem: RowLayout {
                                spacing: 10
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: backupRadio.indicator.width + backupRadio.spacing
                                    spacing: 2
                                    Label {
                                        textFormat: Text.PlainText
                                        // The file is what is picked here; see
                                        // Theme.backupTitle.
                                        objectName: "backupRadioTitle"
                                        text: Theme.backupTitle(backupRadio.modelData.fileName)
                                        color: Theme.text
                                    }
                                    Label {
                                        textFormat: Text.PlainText
                                        objectName: "backupRadioDetails"
                                        Layout.fillWidth: true
                                        elide: Text.ElideMiddle
                                        color: Theme.textMuted
                                        font.family: Theme.dataFamily
                                        font.pointSize: Theme.fontTiny
                                        text: backupRadio.unreadable
                                            ? backupRadio.modelData.error
                                            : ((backupRadio.modelData.label || "").length > 0
                                               && backupRadio.modelData.label !== Theme.backupTitle(backupRadio.modelData.fileName)
                                                   ? "from " + backupRadio.modelData.label + " · " : "")
                                              + root.dateAndEntries(backupRadio.modelData)
                                    }
                                }
                                // Read off a stick whose filesystem was
                                // already damaged: a different thing from
                                // an incomplete backup, and the one the
                                // user has to weigh before restoring.
                                StatusBadge {
                                    visible: backupRadio.modelData.sourceReadOnly === true
                                    label: "EMERGENCY COPY"
                                    badgeColor: Theme.warnIcon
                                    tooltipText: "Taken off a stick that was already damaged. It holds whatever "
                                        + "could still be read; restore it only as a last resort."
                                }
                                StatusBadge {
                                    objectName: "backupStatusBadge"
                                    label: backupRadio.unreadable ? "UNREADABLE" : root.statusLabel(backupRadio.modelData.status)
                                    badgeColor: backupRadio.unreadable ? Theme.danger : root.statusColor(backupRadio.modelData.status)
                                    tooltipText: backupRadio.unreadable ? backupRadio.modelData.error : root.statusTip(backupRadio.modelData)
                                }
                                Label { textFormat: Text.PlainText; font.family: Theme.dataFamily; color: Theme.textMuted; text: Theme.humanBytes(backupRadio.modelData.bytes) }
                            }
                        }
                    }
                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        id: customRadio
                        objectName: "customBackupRadio"
                        visible: root.archiveIsCustom
                        Layout.fillWidth: true
                        ButtonGroup.group: backupGroup
                        checked: root.archiveIsCustom
                        // See backupRadio's comment above: non-empty text
                        // is what keeps FluentWinUI3's indicator pinned
                        // left instead of centered.
                        text: root.archiveReady ? root.chosenTitle : "Chosen file"
                        contentItem: RowLayout {
                            spacing: 10
                            ColumnLayout {
                                Layout.fillWidth: true
                                Layout.leftMargin: customRadio.indicator.width + customRadio.spacing
                                spacing: 2
                                Label { textFormat: Text.PlainText; text: root.archiveReady ? root.chosenTitle : "Chosen file"; color: Theme.text }
                                Label {
                                    textFormat: Text.PlainText
                                    Layout.fillWidth: true
                                    elide: Text.ElideMiddle
                                    color: Theme.textMuted
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontTiny
                                    text: root.controller.archivePath + (root.archiveReady
                                        ? " · " + root.dateAndEntries(root.info) : "")
                                }
                            }
                            StatusBadge {
                                visible: root.archiveReady && root.info.sourceReadOnly === true
                                label: "EMERGENCY COPY"
                                badgeColor: Theme.warnIcon
                                tooltipText: "Taken off a stick that was already damaged. It holds whatever could "
                                    + "still be read; restore it only as a last resort."
                            }
                            StatusBadge {
                                objectName: "customBackupStatusBadge"
                                visible: root.archiveReady
                                label: root.statusLabel(root.info.status)
                                badgeColor: root.statusColor(root.info.status)
                                tooltipText: root.archiveReady ? root.statusTip(root.info) : ""
                            }
                            Label { textFormat: Text.PlainText; visible: root.archiveReady; font.family: Theme.dataFamily; color: Theme.textMuted; text: Theme.humanBytes(root.info.bytes) }
                        }
                    }
                    RowLayout {
                        Layout.topMargin: 4
                        spacing: 8
                        Button { text: "Choose a Backup File…"; flat: true; onClicked: archiveDialog.open() }
                        Button {
                            text: "Refresh"
                            flat: true
                            enabled: root.controller.listingBackups !== true
                            onClicked: if (root.controller.refreshKnownBackups) root.controller.refreshKnownBackups()
                        }
                    }
                }
            }

            PageSection {
                title: "2. Choose a drive"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.disks.length > 0
                            ? "Every removable drive Seabass can see. A drive must be formatted and mounted to receive a restore."
                            : root.controller.listing === true ? "Looking for drives..."
                            : "No removable drives found. Plug one in and it will appear here."
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "chosenDriveGoneLabel"
                        Layout.fillWidth: true
                        visible: root.chosenDriveGone
                        wrapMode: Text.WordWrap
                        color: Theme.danger
                        text: "The drive you chose is no longer where it was (unplugged or mounted again). Choose a drive."
                    }
                    ButtonGroup { id: driveGroup }
                    Repeater {
                        model: root.disks
                        delegate: RadioButton {
                            // A screen reader ticks it as a click does (see SeabassCheckBox).
                            Accessible.onToggleAction: click()
                            Accessible.onPressAction: click()
                            id: driveRadio
                            required property var modelData
                            required property int index
                            objectName: "driveRadio_" + index
                            Layout.fillWidth: true
                            ButtonGroup.group: driveGroup
                            enabled: modelData.usable === true && root.controller.busy !== true
                            checked: root.selectedIndex === index
                            // See backupRadio's comment above: non-empty
                            // text is what keeps FluentWinUI3's indicator
                            // pinned left instead of centered.
                            text: modelData.label.length > 0 ? modelData.label : "(untitled)"
                            onToggled: if (checked) root.applySelection(index)
                            contentItem: RowLayout {
                                spacing: 10
                                opacity: driveRadio.modelData.silent === true ? 0.5 : 1.0
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: driveRadio.indicator.width + driveRadio.spacing
                                    spacing: 2
                                    Label { textFormat: Text.PlainText; text: driveRadio.modelData.label.length > 0 ? driveRadio.modelData.label : "(untitled)"; color: Theme.text }
                                    Label {
                                        textFormat: Text.PlainText
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                        color: Theme.textMuted
                                        font.family: Theme.dataFamily
                                        font.pointSize: Theme.fontTiny
                                        objectName: "driveContentsLabel"
                                        text: driveRadio.modelData.silent === true
                                            ? (driveRadio.modelData.mountPoint || driveRadio.modelData.wholeDiskPath) + " · doesn't answer"
                                            : driveRadio.modelData.hasNoFilesystem
                                            ? driveRadio.modelData.wholeDiskPath + " · no filesystem"
                                            : (driveRadio.modelData.mounted
                                               ? driveRadio.modelData.mountPoint + " · "
                                                 + (driveRadio.modelData.rootEntries.length > 0
                                                    ? driveRadio.modelData.rootEntries.join(", ")
                                                    : (driveRadio.modelData.rootUnlisted ? "contents unknown" : "empty"))
                                               : driveRadio.modelData.devicePath + " · not mounted")
                                    }
                                }
                                StatusBadge {
                                    label: driveRadio.modelData.silent === true ? "Doesn't answer"
                                        : driveRadio.modelData.hasDjLibrary ? "Has a DJ library"
                                        : (driveRadio.modelData.hasNoFilesystem ? "Blank" : (driveRadio.modelData.mounted ? "Mounted" : "Not mounted"))
                                    badgeColor: driveRadio.modelData.silent === true ? Theme.textMuted
                                        : driveRadio.modelData.hasDjLibrary ? Theme.warnIcon : (driveRadio.modelData.usable ? Theme.good : Theme.textMuted)
                                }
                                Button {
                                    visible: driveRadio.modelData.hasNoFilesystem === true && driveRadio.modelData.silent !== true
                                    text: "Format it first…"
                                    flat: true
                                    onClicked: root.formatUsbRequested()
                                }
                                Button {
                                    objectName: "mountDriveButton"
                                    visible: driveRadio.modelData.mounted !== true && driveRadio.modelData.hasNoFilesystem !== true
                                        && driveRadio.modelData.silent !== true
                                        && (driveRadio.modelData.devicePath || "").length > 0
                                    text: "Mount"
                                    flat: true
                                    enabled: root.controller.busy !== true
                                    onClicked: if (root.controller.mount) root.controller.mount(driveRadio.modelData.devicePath)
                                }
                                Label { textFormat: Text.PlainText; font.family: Theme.dataFamily; color: Theme.textMuted; text: Theme.humanBytes(driveRadio.modelData.capacityBytes) }
                            }
                        }
                    }
                }
            }

            PageSection {
                title: "3. What will happen"
                Layout.fillWidth: true
                visible: root.archiveReady && root.selectedDisk !== null
                    && (root.selectedDisk.usable === true || root.selectedDisk.silent === true)
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 6
                    // The home screen's line on the Full Stick Backup card,
                    // here where it costs something: the stick holds changes
                    // its backup does not, and this restore replaces them.
                    WarningBanner {
                        objectName: "changedSinceBackupBanner"
                        visible: root.targetChangedSinceBackup
                        text: root.targetChangedSinceBackup
                            ? (root.targetAdvice.newerUnknown === true
                               ? "The library on this stick is not the one in its last backup, and Seabass cannot tell "
                                 + "which is newer. Restoring replaces the library on the stick. To keep both, first "
                                 + "back the stick up under a new name."
                               : "Update the full stick backup: " + root.targetAdvice.detail
                                 + " Restoring now replaces those changes. To keep them, first back the stick up under a "
                                 + "new name: updating its backup would replace the one you may want to restore.")
                            : ""
                    }
                    GridLayout {
                        Layout.fillWidth: true
                        columns: 2
                        columnSpacing: 16
                        rowSpacing: 6
                        // Which file, by name, where the decision is made:
                        // the list above can be scrolled out of view.
                        Label { textFormat: Text.PlainText; text: "From"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "previewArchiveLabel"
                            Layout.fillWidth: true
                            elide: Text.ElideMiddle
                            font.family: Theme.dataFamily
                            text: root.chosenArchiveText
                        }
                        Label { textFormat: Text.PlainText; text: "Restore"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "previewLabel"
                            font.family: Theme.dataFamily
                            text: root.preview.filesToWrite !== undefined
                                ? root.plural(root.preview.filesToWrite, "file to write", "files to write")
                                  + " (" + Theme.humanBytes(root.preview.bytesToWrite) + "), "
                                  + root.preview.filesUnchanged + " already there"
                                  + (root.preview.filesUnchanged > 0 ? ", checked first" : "")
                                  + (root.preview.filesHeldBack > 0 ? ", " + root.preview.filesHeldBack + " held back" : "")
                                : "Analyzing…"
                        }
                        Label { textFormat: Text.PlainText; text: "On the drive"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                        Label {
                            textFormat: Text.PlainText
                            font.family: Theme.dataFamily
                            text: root.plural(root.preview.extras || 0, "file or folder", "files or folders") + " not in the backup"
                                + (root.removesExtras ? ", will be removed" : ", kept")
                        }
                        Label {
                            textFormat: Text.PlainText
                            visible: freeSpaceLabel.visible
                            text: "Free space"
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                        Label {
                            textFormat: Text.PlainText
                            id: freeSpaceLabel
                            objectName: "freeSpaceLabel"
                            visible: root.preview.filesToWrite !== undefined
                            font.family: Theme.dataFamily
                            color: root.preview.enoughFreeSpace === false ? Theme.danger : Theme.good
                            text: (root.preview.freeBytes !== undefined
                                    ? Theme.humanBytes(root.preview.freeBytes) + " available, " : "Could not be measured, ")
                                + Theme.humanBytes(root.preview.bytesToWrite) + " needed"
                        }
                    }
                    // Not a reason to stop: the figures already describe what
                    // will be restored -- the backup's last complete state.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "rollbackNote"
                        visible: root.preview.rollsBackUnfinishedUpdate === true
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnIcon
                        text: "The last update of this backup did not finish. Restoring uses the backup's last complete state, as shown above."
                    }
                    // #499: a library whose last changes were not finished,
                    // with what this restore does with it. Not a question:
                    // where the restore replaces the library, nothing is
                    // asked, and where it leaves it, the line says what helps.
                    IconLabel {
                        objectName: "notEjectedNote"
                        readonly property var notes: root.preview.logNotes || []
                        visible: notes.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnIcon
                        iconName: "dialog-warning"
                        text: notes.length === 0 ? ""
                            : ["This stick was not ejected properly last time."].concat(
                                  notes.map(note => root.removesExtras ? note.textExact : note.text)).join("\n")
                    }
                    // The central directory is metadata, written once, up
                    // front -- it can list a perfectly plausible file count
                    // and byte total while the entries themselves have no
                    // data behind them. This is the one signal available
                    // before actually restoring finds out file by file, so
                    // it gets its own unmissable line rather than folding
                    // into the ordinary "N problems" count restore reports
                    // afterward.
                    IconLabel {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        visible: (root.info.unreadableEntries || 0) > 0
                        color: Theme.danger
                        iconName: "dialog-warning"
                        text: root.info.unreadableEntries + " of " + root.info.entries
                            + " entries in this backup have no readable data. The archive may be damaged"
                            + ((root.info.unreadableEntries || 0) * 2 > (root.info.entries || 1)
                               ? " and this restore will be refused." : "; the rest can still be restored.")
                    }
                    SeabassCheckBox {
                        objectName: "exactCheckBox"
                        text: "Exact restore: also remove files and folders that aren't in the backup"
                        checked: root.exact
                        onCheckedChanged: root.exact = checked
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.leftMargin: 28
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "Asks you to type the drive's name before starting."
                    }
                    IconLabel {
                        objectName: "extrasStayNote"
                        visible: root.extrasStay.length > 0
                        Layout.fillWidth: true
                        Layout.leftMargin: 28
                        wrapMode: Text.WordWrap
                        color: Theme.warnIcon
                        iconName: "dialog-warning"
                        text: "An exact restore from this backup removes nothing, because " + root.extrasStay
                            + ", so Seabass cannot tell which files are extra."
                    }
                    SeabassCheckBox {
                        objectName: "checkEveryFileCheckBox"
                        text: "Check every file (slower)"
                        checked: root.checkEveryFile
                        onCheckedChanged: root.checkEveryFile = checked
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "checkEveryFileHint"
                        Layout.leftMargin: 28
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "Files with the same size and time as in the backup are normally trusted and skipped. "
                            + "This reads and compares them too, which finds files a failing stick has damaged. "
                            + "Seabass does this by itself after read errors on this stick."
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
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                Button {
                    objectName: "openConfirmButton"
                    text: "Restore Onto " + (root.selectedDisk ? (root.selectedDisk.label.length > 0 ? root.selectedDisk.label : "Drive") : "Drive") + "…"
                    highlighted: true
                    enabled: root.canRestore
                    onClicked: confirmDialog.open()
                }
            }
        }
    }

    // A restore once it has started: on top of the form, not at its foot,
    // where it used to land below the fold -- see TransferOverlay.qml.
    readonly property bool restoring: root.controller.restoring === true
    readonly property bool hasResult: root.result.filesWritten !== undefined
    // A restore refused or failed before it produced a report says why
    // here too: the page's own error line is at the top of the form,
    // scrolled away by the time Restore was pressed.
    property bool restoreStarted: false
    property bool reportDismissed: false
    onRestoringChanged: {
        if (root.restoring) {
            root.restoreStarted = true;
            root.reportDismissed = false;
        } else if (root.restoreStarted && root.backupAdvisor && typeof root.backupAdvisor.reassessAll === "function") {
            // Finished or stopped part-way, the stick is not what the
            // advisor read: it reads again, as it does when Home comes
            // back, so the warning above is about the stick as it is now.
            root.backupAdvisor.reassessAll();
        }
    }
    // What a restore cut off by a pull offers once its stick is back
    // (#232), said in the form and in the report that covers it.
    // Carry On relies on the confirmation given before the restore began,
    // so the page says what it overwrites, with the check's advice too.
    readonly property string carryOnReplaces: "Files of the backup that were changed on the stick since are replaced "
        + "by the backup's version."
    readonly property string carryOnText: ((root.controller.carryOnAdvice || "").length > 0
        ? root.controller.carryOnAdvice
        : "The USB Stick is back and checked. Carry On restores the same backup onto it again and "
          + "reads every file, so one the pull cut short is written again.") + " " + root.carryOnReplaces
    readonly property string carryOnSubject: root.controller.carryOnSubject || ""

    readonly property bool failedWithoutReport: root.restoreStarted && !root.restoring && !root.hasResult
        && root.controller.errorMessage.length > 0

    TransferOverlay {
        id: restoreOverlay
        objectName: "restoreOverlay"
        anchors.fill: parent
        active: root.restoring || (!root.reportDismissed && (root.hasResult || root.failedWithoutReport))
        title: root.restoring
            ? "Restoring onto " + (root.selectedDisk ? (root.selectedDisk.label.length > 0 ? root.selectedDisk.label : "the drive")
                                                     : (root.resumed && root.stickJobs && (root.stickJobs.runningName || "").length > 0
                                                        ? root.stickJobs.runningName : "the drive"))
            : (root.hasResult && !root.controller.result.leftPartly ? "Restore finished" : "Restore stopped")

        // Which backup this is, by its file, while it runs and in the
        // report after: the form that named it is covered.
        Label {
            textFormat: Text.PlainText
            objectName: "overlayArchiveLabel"
            Layout.fillWidth: true
            elide: Text.ElideMiddle
            font.family: Theme.dataFamily
            color: Theme.textMuted
            text: "From " + root.chosenFileName
        }

        StickWriteWarning {
            objectName: "restoreStickWarning"
            Layout.fillWidth: true
            visible: root.restoring
            text: "Do not remove the drive until this finishes."
                + (root.controller.comparesAfterACut === true
                   ? (root.controller.comparesForThePlace === true
                       ? " The last restore or copy onto a USB Stick in this place did not finish" : " The last restore or copy onto it did not finish")
                     + ", so every file already there is compared with the "
                     + "backup first. That can take a while, and is only done until a restore is complete." : "")
        }

        // Progress while restoring: same shape as StickBackupPage's
        // backup progress (phase strip, bar, rate, ETA, current file).
        TransferProgressFrame {
            objectName: "restoreProgressFrame"
            Layout.fillWidth: true
            visible: root.controller.restoring === true
            phases: root.removesExtras ? ["analyzing", "comparing", "writing", "removing", "flushing", "checking"]
                               : ["analyzing", "comparing", "writing", "flushing", "checking"]
            // Reading what is already there and writing the rest have a
            // byte total and share the bar; the other phases sweep.
            determinatePhases: ["comparing", "writing"]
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
            cancelButtonObjectName: "cancelRestoreButton"
            onCancelRequested: root.controller.cancel()
        }

        // Result report. Problems are counted, not listed, until asked
        // for: a stick yanked mid-restore used to produce one error per
        // remaining file, a wall of text with nothing to do about it.
        TransferResultFrame {
            id: resultFrame
            objectName: "restoreResultFrame"
            Layout.fillWidth: true
            result: root.result
            errorMessage: root.controller.errorMessage
            statusMessage: root.controller.statusMessage
            busy: root.controller.busy === true
            // The overlay's Close below is the one way out, and it does
            // what Start Over did; a second button for the same thing
            // inside the report was the "Close and Done" complaint again.
            startOverVisible: false
            // The disk just restored onto: the report is only on screen
            // until Close, and nothing else moves the selection while
            // it is.
            onRepairLibraryRequested: root.libraryHealthRequested(
                (root.selectedDisk && root.selectedDisk.label) || "",
                (root.selectedDisk && root.selectedDisk.rekordboxPath) || "",
                (root.selectedDisk && root.selectedDisk.enginePath) || "")
        }


        Label {
            textFormat: Text.PlainText
            objectName: "restoreFailedLabel"
            Layout.fillWidth: true
            visible: root.failedWithoutReport
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: root.controller.errorMessage
        }

        // A restore the pull cut off: the report says that Seabass waits
        // for the stick, and offers Carry On here once it is back, since
        // this report covers the form (#232).
        Label {
            textFormat: Text.PlainText
            objectName: "overlayWaitingLabel"
            Layout.fillWidth: true
            visible: !root.restoring && root.controller.waitingForStick === true
            wrapMode: Text.WordWrap
            text: root.controller.waitingText
        }
        RowLayout {
            objectName: "overlayCarryOnRow"
            Layout.fillWidth: true
            visible: !root.restoring && root.controller.canCarryOn === true
            spacing: Theme.rowSpacing
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: root.carryOnText
                }
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    visible: text.length > 0
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: root.carryOnSubject
                }
            }
            Button {
                objectName: "overlayCarryOnButton"
                text: "Carry On"
                highlighted: true
                onClicked: root.controller.carryOn()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: !root.restoring
            spacing: Theme.rowSpacing
            Item { Layout.fillWidth: true }
            // One way out, and it is the one a full backup ends with too:
            // back to the form, as it was, to pick another backup or drive
            // or leave. StickBackupPage finishes in place and leaves the
            // way back to the header's breadcrumb; this does the same. A
            // "Done" beside it that popped the page was a second answer
            // to the same question, and the two read as synonyms.
            //
            // Closing also clears the report and looks at the drives
            // again: the form under the overlay still holds the preview
            // from before the restore ("14 files to write"), and a second
            // restore should start from what the drive holds now. The
            // drive stays the one the user chose; if it is gone, none is
            // chosen until the user picks one.
            Button {
                objectName: "closeReportButton"
                // The restore wrote everything and only the library it
                // came from has rows to repair: the report's own "Repair
                // in Library Health" is the way forward, and this is the
                // way to leave it be.
                // While the findings are collapsed there is nothing on
                // view to ignore, so it says "Close"; with them open it
                // is the way to leave them be.
                text: resultFrame.libraryIssueOnly && resultFrame.findingsShown ? "Ignore" : "Close"
                // Carry On is the way forward when it is offered.
                highlighted: root.controller.canCarryOn !== true
                ToolTip.visible: hovered
                ToolTip.text: "Clear this report and look for drives again. Files already restored are kept and skipped next time. "
                    + "A Carry On offered or waited for stays on the page."
                onClicked: {
                    // The chosen drive is kept through the refresh (see
                    // reconcileDriveChoice) and analysed again whatever
                    // the list says, since the restore just wrote to it.
                    // If the list did not change, disksChanged never
                    // comes, so the preview is asked for here.
                    root.reportDismissed = true;
                    root.resumed = false;
                    if (root.controller.clearResult) root.controller.clearResult();
                    root.freshPreviewWanted = true;
                    if (root.controller.refresh) root.controller.refresh();
                    if (root.freshPreviewWanted) {
                        root.freshPreviewWanted = false;
                        root.reconcileDriveChoice(true);
                    }
                }
            }
        }
    }
}
