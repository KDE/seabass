// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The cards of one tool group for one stick, as the home screen's pane
// shows them beside the rail: Explore, Sync, Backup or Maintain. Every
// card keeps the rule it had in the old home list (when it shows, when
// it is enabled, when it goes read-only and what it says then) and asks
// for the same page with the same arguments; only the grouping is new.
Item {
    id: root
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    // The stick model's row (see StickHeaderRow for its roles).
    required property var row
    // "explore", "sync", "backup" or "maintain".
    required property string group
    required property var mediaController
    required property var appSettingsController
    required property var backupAdvisor
    // The edit-lock registry (EditSessionRegistry; a fake in tests), or
    // null where nothing is wired: no library is then ever locked.
    property var editRegistry: null
    property int columns: 2
    property bool large: true

    // Nothing to show for this row in this group: a stick with no
    // library, or a browsed backup, in a group whose cards all need one.
    readonly property bool empty: {
        switch (root.group) {
        case "explore":
            return !(root.showBrowse || root.showCompare || root.showStatistics || root.showDeviceProfile
                     || root.showPerformance);
        case "sync":
            return !(root.showSync || root.showRekordboxExportSync || root.showBeatGrids || root.showMetadataBackup
                     || root.showRestoreMetadata || root.showCreateEngine);
        case "backup":
            return !(root.showFullStickBackup || root.showUpdateStick || root.showRestoreBackup
                     || root.showManageBackups || root.showUpdateBackupStick || root.showCreateBackupStick || root.showCreateLibraries
                     || root.showFormat);
        case "maintain":
            return !(root.showCleanUp || root.showLibraryHealth);
        default:
            return true;
        }
    }

    // How far a card's text sits from this item's left edge, so the pane
    // can put the stick's name and the group heading on the same line.
    // The cards sit at this item's left edge and are all alike, so any
    // one's inset is every one's; Browse Library's exists for every row,
    // shown or not.
    readonly property real textInset: browseLibraryCard.textInset

    signal browseRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal playlistDiffRequested(string stickLabel, string rekordboxPath, string enginePath)
    // Maintain's clean-up cards (they had a Housekeeping page of their own).
    signal duplicatesStatsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal cleanupRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal pendingDeletionsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal junkCueCleanupRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal alignCuePointsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal recordingsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal libraryHealthRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal stickStatisticsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal stickPerformanceRequested(string stickLabel, string rekordboxPath, string enginePath, string mountPoint)
    signal engineLibraryCreatorRequested(string stickLabel, string rekordboxPath)
    signal librariesCreatorRequested(string stickLabel, string mountPoint)
    signal settingsRequested(string stickLabel, string pioneerRoot)
    signal syncRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal rekordboxExportSyncRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal beatGridsWaveformsRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal fullStickBackupRequested(string stickLabel, string rekordboxPath, string enginePath)
    // `currentArchivePath`: this stick's own full backup, when the advisor
    // matched one to it; Manage Backups lists it first.
    signal manageBackupsRequested(string stickLabel, string currentArchivePath)
    signal formatUsbRequested()
    signal restoreStickBackupRequested(string mountPoint, string devicePath, string archivePath, string stickLabel)
    signal updateBackupStickRequested(string stickLabel, string rekordboxPath, string enginePath)
    signal metadataBackupRequested(string stickLabel, string rekordboxPath, string enginePath, string libraryId)
    signal metadataRestoreRequested(string stickLabel, string rekordboxPath, string enginePath, string libraryId)
    signal cloneStickRequested(string sourceLabel, string sourceRekordboxPath, string sourceEnginePath,
                               string targetMountPoint, string targetLabel, bool targetHasLibrary)
    // A read-only card clicked while another instance holds the lock:
    // the page explains who holds it (StickListPage.explainLock).
    signal explainLockRequested(string libraryId)

    // ---- The row, read defensively: a fake row may lack a role.
    readonly property bool hasRow: root.row !== null && root.row !== undefined
    readonly property string label: root.hasRow ? String(root.row.label || "") : ""
    readonly property string mountPoint: root.hasRow ? String(root.row.mountPoint || "") : ""
    readonly property string devicePath: root.hasRow ? String(root.row.devicePath || "") : ""
    readonly property string rekordboxPath: root.hasRow ? String(root.row.rekordboxPath || "") : ""
    readonly property string enginePath: root.hasRow ? String(root.row.enginePath || "") : ""
    readonly property string libraryId: root.hasRow ? String(root.row.libraryId || "") : ""
    readonly property bool mounted: root.hasRow && root.row.mounted === true
    readonly property bool hasRekordbox: root.hasRow && root.row.hasRekordbox === true
    readonly property bool hasEngine: root.hasRow && root.row.hasEngine === true
    readonly property bool isFolder: root.hasRow && root.row.isFolder === true
    readonly property bool isBrowsedBackup: root.hasRow && root.row.isBrowsedBackup === true
    // A library is on the stick, but the system will not let Seabass
    // open it: hasRekordbox and hasEngine are false, as for none, and
    // Browse stays in sight, disabled, to say why.
    readonly property bool libraryAccessDenied: root.hasRow && root.row.libraryAccessDenied === true
    // The stick has not answered since it came: what is on it is not known,
    // so it is offered nothing until it does.
    readonly property bool unanswered: root.hasRow && root.row.unanswered === true
    // The kernel mounted this stick read-only, which is what a damaged
    // filesystem looks like after an unclean unplug. Nothing can be
    // written until it has been checked, so every card that writes goes
    // read-only too and points at Library Health, which offers the repair.
    readonly property bool stickReadOnly: root.hasRow && root.row.readOnly === true
    // Whether it is mounted read-only is read off the GUI thread and has
    // not been answered yet (or the stick does not answer at all). Not
    // known is not writable: the writing cards stay closed until it is,
    // without the badge, which would flash by on every stick plugged in.
    readonly property bool stickWriteUnknown: root.hasRow && root.row.readOnlyKnown === false
    readonly property bool stickNotWritable: root.stickReadOnly || root.stickWriteUnknown

    readonly property bool hasKnownLibrary: root.hasRekordbox || root.hasEngine
    // Which cards a row may offer that write: a library, and not a stick
    // backup being browsed. Every writing card binds to this one line.
    readonly property bool writable: root.hasKnownLibrary && !root.isBrowsedBackup
    // Another instance is editing this stick's library: every card that
    // would change it goes read-only.
    readonly property bool lockedByOther: root.libraryId.length > 0 && root.editRegistry !== null
        && root.editRegistry !== undefined && root.editRegistry.lockedByOther.indexOf(root.libraryId) >= 0
    // What a card that writes says when the stick itself is the reason
    // it cannot: a click opens Library Health rather than only
    // explaining, since the repair lives there.
    readonly property string readOnlyNote:
        "This stick cannot be written to. Library Health says why, and what to do."
    readonly property string lockNote: "Another Seabass instance is editing this library"
    readonly property string checkingNote:
        "Seabass is still checking whether this stick can be written to. This takes a moment; if it stays like this, the stick is not answering: unplug it and plug it in again."
    // Why a writing card is closed, the stick's own reason first.
    readonly property string writeBlockNote: root.stickReadOnly ? root.readOnlyNote
        : root.stickWriteUnknown ? root.checkingNote : root.lockNote
    // The badge is for a finding, not for an answer still on its way.
    readonly property bool writeBlockMarked: root.stickReadOnly || root.lockedByOther
    // What the backup advisor found for this stick; null until it has looked.
    readonly property var advice: root.backupAdvisor && root.backupAdvisor.advice
        ? (root.backupAdvisor.advice[root.mountPoint] || null) : null
    readonly property string adviceState: root.advice ? root.advice.state : ""
    // The verdict stands unless the cues turn out different, and they are
    // still being read: said beside the verdict for the seconds that takes.
    readonly property bool cuesPending: root.advice !== null && root.advice.cuesPending === true
    // Another mounted stick whose library could be copied onto this empty
    // one / is a newer copy of this stick's library.
    readonly property var cloneSource: root.advice && root.advice.cloneSource && root.advice.cloneSource.kind === "stick"
        ? root.advice.cloneSource : null
    // Every mounted stick whose library could be copied onto this one,
    // newest first; the advisor's cloneSource is its first. With two or
    // more the card asks which, instead of taking the newest: with a live
    // stick and a test stick both plugged in, the test stick is often the
    // one written last (Sebastian 2026-10-17). An advice without the list
    // (an older stub) offers the one source.
    readonly property var cloneSources: {
        // A JS array from a stub or a QVariantList from the advisor: both
        // index and count, neither is relied on to be an Array.
        const raw = root.advice ? root.advice.cloneSources : undefined;
        const listed = [];
        for (let i = 0; raw && i < (raw.length || 0); ++i) {
            if (raw[i] && raw[i].kind === "stick") {
                listed.push(raw[i]);
            }
        }
        if (listed.length > 0) {
            return listed;
        }
        return root.cloneSource !== null ? [root.cloneSource] : [];
    }
    readonly property var updateSource: root.advice && root.advice.updateSource && root.advice.updateSource.kind !== "none"
        ? root.advice.updateSource : null
    function requestClone(source) {
        root.cloneStickRequested(source.label, source.rekordboxPath, source.enginePath, root.mountPoint, root.label, false);
    }
    // "Which stick to copy from": one row per candidate, the newest first,
    // one that does not fit greyed out and saying so.
    SeabassDialog {
        id: cloneSourceDialog
        objectName: "cloneSourceDialog"
        severity: SeabassDialog.Question
        title: "Copy which stick onto " + (root.label.length > 0 ? root.label : "this stick") + "?"
        standardButtons: Dialog.Cancel
        ColumnLayout {
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Repeater {
                model: root.cloneSources
                delegate: Button {
                    id: sourceChoice
                    required property var modelData
                    required property int index
                    objectName: "cloneSourceChoice_" + index
                    Layout.fillWidth: true
                    readonly property string busyReason: root.sourceReason(modelData)
                    enabled: modelData.enoughSpace !== false && busyReason.length === 0
                    text: modelData.label
                        + (modelData.modifiedAt && modelData.modifiedAt.length > 0
                           ? ", last written " + modelData.modifiedAt.replace("T", " ").substring(0, 16) : "")
                        + (modelData.usedBytes > 0 ? ", " + Theme.humanBytes(modelData.usedBytes) : "")
                        + (modelData.enoughSpace === false ? " (does not fit)" : "")
                        + (busyReason.length > 0 ? " (wait for the backup or restore)" : "")
                    onClicked: {
                        root.requestClone(sourceChoice.modelData);
                        cloneSourceDialog.close();
                    }
                }
            }
        }
    }
    // The full backup the advisor matched to this stick, by its library or
    // its hardware. Not "label": two sticks called NO NAME would put the
    // other one's backup first, marked "This stick", next to Delete. Not
    // "newest" either: that is only the most recent backup of anything.
    readonly property string currentArchivePath: root.advice && root.advice.backupPath
        && ["fingerprint", "identifier"].indexOf(root.advice.matchedBy) >= 0 ? String(root.advice.backupPath) : ""
    // The advisor is reading this stick's backups and has no verdict yet:
    // what the Full Stick Backup card would say is not known, so it says
    // it is scanning. Asked per stick, not of the advisor's busy, which
    // holds until the slowest of every queued stick has been read.
    readonly property bool scanningBackups: root.advice === null && root.mountPoint.length > 0
        && root.backupAdvisor && root.backupAdvisor.pending !== undefined && root.backupAdvisor.pending !== null
        && root.backupAdvisor.pending.indexOf(root.mountPoint) >= 0
    // In flight (mount, unmount, or an automatic mount) via this row's
    // own devicePath, not the app-wide busy flag.
    readonly property bool thisRowBusy: root.mediaController.busy
        && root.mediaController.busyDevicePath === root.devicePath
    // A disabled card's reason when the stick has no library at all.
    readonly property string noLibraryReason: root.libraryAccessDenied
        ? LibraryAccess.deniedHeadline + " " + LibraryAccess.deniedAdvice
        : "No rekordbox or Engine library on this stick"

    // ---- Which card shows, one line each, the rules of the old list.
    // Every writing card is withheld for a browsed backup (`writable`):
    // its analysis files are in the archive, not on disk, and its
    // directory is replaced on the next open. Browse, Statistics and
    // Metadata Backup only read, and stay.
    readonly property bool showBrowse: root.hasKnownLibrary || root.libraryAccessDenied
    // Reads the same catalogs Browse does.
    readonly property bool showCompare: root.hasKnownLibrary
    readonly property bool showStatistics: root.hasKnownLibrary
    readonly property bool showDeviceProfile: root.writable
    // Needs no library, but a stick: a browsed backup or an opened
    // folder is on this computer, and measuring it says nothing.
    readonly property bool showPerformance: root.mounted && !root.unanswered && !root.isBrowsedBackup && !root.isFolder
    readonly property bool showSync: root.writable
    // Needs both catalogs, so it is hidden rather than disabled without
    // them. Out of the experimental setting since 2026-10-10.
    readonly property bool showRekordboxExportSync: root.writable && root.hasRekordbox && root.hasEngine
    // rekordbox's beat grids and waveforms into the Engine library: from
    // one catalog to the other on one stick, so, like Sync after Rekordbox
    // Export, hidden rather than disabled without both.
    // Experimental (see docs/experimental-features.md).
    readonly property bool showBeatGrids: root.writable && root.hasRekordbox && root.hasEngine
        && root.appSettingsController.experimentalFeaturesEnabled === true
    // Hidden once the stick has an Engine Library rather than shown
    // disabled. Out of the experimental setting since 2026-11-19.
    readonly property bool showCreateEngine: root.writable && !root.hasEngine
    // The four cards the stick's Backups page used to hold, with its
    // rules: offered wherever that page's card was (`writable`).
    readonly property bool showFullStickBackup: root.writable
    // A newer copy of this stick's library exists: on another mounted
    // stick (copied via its backup) or as the disk backup itself
    // (restored). An opened folder library has no device path; "update
    // from the stick" onto it would, in exact mode, delete whatever that
    // local folder holds that the stick does not.
    readonly property bool showUpdateStick: root.writable && root.updateSource !== null && root.devicePath.length > 0
    readonly property bool showManageBackups: root.writable
    // This stick against the one it is backed up on (#348). Experimental
    // (docs/experimental-features.md): it only compares so far.
    readonly property bool showUpdateBackupStick: root.writable
        && root.appSettingsController.experimentalFeaturesEnabled === true
    readonly property bool showMetadataBackup: root.hasKnownLibrary
    readonly property bool showRestoreMetadata: root.writable
    // Only when another mounted stick has a library to copy onto this
    // empty one; restoring from this computer is Restore Backup's job.
    readonly property bool showCreateBackupStick: !root.hasKnownLibrary && !root.unanswered && !root.isFolder && root.cloneSource !== null
    // Empty libraries on a stick that has none (#367). Not where one is
    // there that Seabass may not open. Experimental
    // (docs/experimental-features.md), as Track Import, which fills them.
    readonly property bool showCreateLibraries: !root.hasKnownLibrary && !root.unanswered && !root.isFolder && !root.isBrowsedBackup
        && !root.libraryAccessDenied && root.hasRow && root.row.hasOneLibrary !== true
        && root.appSettingsController.experimentalFeaturesEnabled === true
    // Restore Backup is one card for both kinds of stick: an empty one
    // (the disaster case, a blank replacement drive) and one with a
    // library (its own full backup put back). A folder row has no
    // devicePath to restore a whole stick through.
    readonly property bool showRestoreBackup: (!root.hasKnownLibrary && !root.unanswered && !root.isFolder)
        || (root.writable && root.devicePath.length > 0)
    // How many full stick backups this computer holds (the page's
    // HomeBackupsController); -1 while not known, which greys nothing.
    property int fullBackupCount: -1
    // Something Restore Backup could put back: a backup on this computer,
    // or one the advisor matched to this stick. With neither, the card is
    // grey and says so, rather than opening a page that finds nothing.
    readonly property bool restoreHasSource: root.fullBackupCount !== 0
        || root.adviceState === "restore" || root.currentArchivePath.length > 0
    readonly property bool showCleanUp: root.writable

    // What two of Maintain's cards say before they are opened: whether
    // earlier cleanups left files to delete, and what recordings the
    // players left. Both are cheap (a small text file and a stat per
    // entry; a directory listing), so they are taken when Maintain shows
    // and again on the way back home, never for a group not on screen.
    // Made on first use, one of each; tests set their own stand-ins.
    property var pendingProbe: null
    property var recordingsProbe: null
    Component { id: pendingProbeComponent; CleanupController {} }
    Component { id: recordingsProbeComponent; RecordingsController {} }
    property int pendingCount: 0
    // The backups from earlier saves the same page prunes: the probe lists
    // them on a worker after loadPendingDeletionsOnly(), so the count
    // arrives a moment after the files' one and the card follows it.
    readonly property int staleBackupCount: root.pendingProbe !== null ? root.pendingProbe.staleBackupCount : 0
    readonly property string orphanedSummary: {
        const parts = [];
        if (root.pendingCount > 0) {
            parts.push(root.plural(root.pendingCount, "orphaned file", "orphaned files"));
        }
        if (root.staleBackupCount > 0) {
            parts.push(root.plural(root.staleBackupCount, "old backup", "old backups"));
        }
        return parts.join(" and ");
    }
    property var recordingsSummary: ({count: 0, bytes: 0, sources: []})
    readonly property int recordingCount: root.recordingsSummary.count || 0
    property bool hasOneLibrary: false
    function refreshMaintain() {
        if (root.group !== "maintain" || !root.showCleanUp) {
            return;
        }
        if (root.pendingProbe === null) {
            root.pendingProbe = pendingProbeComponent.createObject(root);
        }
        if (root.recordingsProbe === null) {
            root.recordingsProbe = recordingsProbeComponent.createObject(root);
        }
        // The list is the stick's, whichever catalog's cleanup orphaned a
        // file, so one load through either path counts it all; right after
        // loading nothing is ticked, so the count is of the whole list.
        if (root.hasEngine) {
            root.pendingProbe.loadPendingDeletionsOnly("engine", root.enginePath);
        } else {
            root.pendingProbe.loadPendingDeletionsOnly("rekordbox", root.rekordboxPath);
        }
        root.pendingCount = root.pendingProbe.pendingDeletionsCount;
        root.hasOneLibrary = root.hasRekordbox && root.pendingProbe.hasOneLibrary(root.rekordboxPath);
        root.recordingsSummary = root.recordingsProbe.summarize(root.rekordboxPath, root.enginePath);
    }
    // Later, not at once: a handler on `row` runs before the bindings
    // read off it (showCleanUp, the paths) have caught up, so a stick
    // whose library was found after the row first came was asked about
    // with the row before it, found not writable, and its recordings
    // never counted.
    onGroupChanged: Qt.callLater(root.refreshMaintain)
    Component.onCompleted: root.refreshMaintain()
    onRowChanged: Qt.callLater(root.refreshMaintain)
    // "3 recordings, 5.8 GiB, from Engine DJ OS and a Pioneer deck"
    readonly property string recordingsSubtitle: {
        const count = root.recordingCount;
        if (count <= 0) {
            return root.recordingsSummary.unreadable === true
                ? "Could not read the recording folders on this stick"
                : "No recordings on this stick";
        }
        const names = {engine: FormatLabels.engineDjOs, pioneer: "a Pioneer deck", alphatheta: "an AlphaTheta deck"};
        const from = (root.recordingsSummary.sources || []).map(key => names[key] || key);
        const fromText = from.length === 0 ? ""
            : ", from " + (from.length === 1 ? from[0]
                : from.slice(0, from.length - 1).join(", ") + " and " + from[from.length - 1]);
        return count + (count === 1 ? " recording, " : " recordings, ")
            + Theme.humanBytes(root.recordingsSummary.bytes) + fromText;
    }
    readonly property bool showLibraryHealth: root.writable
    // There is no drive behind a folder row to erase.
    readonly property bool showFormat: !root.isFolder && !root.unanswered

    // A backup or a restore has this stick (#342): a card that would write
    // to it, erase it or measure it is closed, saying what holds it and
    // when to come back (EditSessionRegistry.jobRefusal, the sentence the
    // action itself is refused with). The job's own card stays open: it
    // shows the job. Other sticks' cards are not touched.
    // A restore onto this stick that did not finish (#232): {found, backupName}, or an empty map.
    // Read again whenever the record is written.
    readonly property var unfinishedRestore: {
        const reg = root.editRegistry;
        if (!root.hasRow || !root.mounted || root.mountPoint.length === 0 || reg === null || reg === undefined
                || typeof reg.unfinishedRestoreAt !== "function" || reg.unfinishedRestoresRevision < 0) {
            return ({});
        }
        return reg.unfinishedRestoreAt(root.mountPoint) || ({});
    }
    readonly property bool restoreNotFinished: root.unfinishedRestore.found === true
    // A restore or a copy whose last files did not all arrive (#532): what
    // is read of the stick until it is unplugged says nothing about it.
    readonly property string notAllTakenText: root.unfinishedRestore.notAllTaken !== true ? ""
        : root.unfinishedRestore.notAllTakenAgain === true
          ? "This USB Stick again did not take everything written to it. It may be failing: use another one"
          : "This USB Stick did not take everything written to it. Unplug it and plug it in again"
    function jobReason(action) {
        const reg = root.editRegistry;
        if (!root.hasRow || reg === null || reg === undefined || typeof reg.jobRefusal !== "function") {
            return "";
        }
        // Read again whenever a job's hold comes or goes.
        const holds = reg.writesRunning + (reg.stickJobRunning ? 1 : 0);
        return holds >= 0 ? reg.jobRefusal(root.libraryId, action, root.mountPoint) : "";
    }
    // A restore onto this stick closes every card, Browse included (#342):
    // nothing on the stick is read while it is being replaced. Empty for a
    // backup, which only reads the stick, and for a restore's source.
    readonly property string browseReason: root.jobReason("browse")
    readonly property string restoreReason: root.jobReason("open")

    // The same for a stick a Clone or an Update would copy from (#342): a
    // backup or a restore that has it, or a restore reading a backup of
    // it, which the copy would bring up to date first
    // (EditSessionRegistry.copyFromRefusal, the sentence the copy itself
    // is refused with).
    function sourceReason(source) {
        const reg = root.editRegistry;
        if (!source || !source.mountPoint || reg === null || reg === undefined
                || typeof reg.copyFromRefusal !== "function") {
            return "";
        }
        // Read again whenever a job's hold comes or goes.
        const holds = reg.writesRunning + (reg.stickJobRunning ? 1 : 0);
        return holds >= 0 ? reg.copyFromRefusal("", String(source.mountPoint)) : "";
    }
    readonly property string updateSourceReason: root.updateSource !== null && root.updateSource.kind === "stick"
        ? root.sourceReason(root.updateSource) : ""

    // A writing card clicked while it is read-only: a stick mounted
    // read-only goes to Library Health, which can repair it; a library
    // another instance holds has the lock explained.
    function explainWriteBlock() {
        if (root.stickReadOnly) {
            root.libraryHealthRequested(root.label, root.rekordboxPath, root.enginePath);
        } else if (root.stickWriteUnknown && !root.lockedByOther) {
            // Nothing to open: the card's tooltip says what is going on.
        } else {
            root.explainLockRequested(root.libraryId);
        }
    }

    implicitHeight: content.implicitHeight

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        spacing: 0

        // A group with nothing to offer this stick says so, under the
        // heading the pane shows, rather than leaving a blank.
        Label {
            textFormat: Text.PlainText
            objectName: "nothingHereLabel"
            Layout.fillWidth: true
            // On the pane's one text edge, with the cards' text and the
            // group heading above it.
            Layout.leftMargin: root.textInset
            visible: root.empty
            text: "Nothing here for this stick."
            color: Theme.textMuted
            wrapMode: Text.WordWrap
        }

        GridLayout {
            id: grid
            objectName: "actionGrid"
            Layout.fillWidth: true
            visible: !root.empty

            // A disabled card says why on hover. It cannot itself: a
            // disabled control gets no hover events, its handlers and
            // children none either. The grid can, and finds the card under
            // the pointer.
            HoverHandler { id: disabledCardHover }
            readonly property var disabledCardUnderPointer: {
                if (!disabledCardHover.hovered) {
                    return null;
                }
                const at = disabledCardHover.point.position;
                const card = grid.childAt(at.x, at.y);
                return card && card.disabledReason !== undefined && !card.enabled
                    && card.disabledReason.length > 0 ? card : null;
            }
            ToolTip {
                objectName: "disabledCardTip"
                parent: grid.disabledCardUnderPointer ?? grid
                visible: grid.disabledCardUnderPointer !== null
                delay: 400
                text: grid.disabledCardUnderPointer ? grid.disabledCardUnderPointer.disabledReason : ""
            }
            columns: Math.max(1, root.columns)
            columnSpacing: Theme.rowSpacing
            rowSpacing: Theme.rowSpacing

            // Every column the same width, whatever each card's text
            // would ask for on its own.
            readonly property real cellWidth: Math.max(0, (root.width - (grid.columns - 1) * grid.columnSpacing)
                                                          / grid.columns)

            // ---- Explore
            ActionCard {
                id: browseLibraryCard
                objectName: "browseLibraryCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Browse Library"
                cardSubtitle: root.libraryAccessDenied && !root.hasKnownLibrary ? "Seabass is not allowed to read this stick"
                                                       : "View tracks, playlists and cues"
                cardIcon: "view-media-track"
                visible: root.group === "explore" && root.showBrowse
                enabled: root.browseReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.browseReason.length > 0 ? root.browseReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.browseRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "comparePlaylistsCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Compare Playlists"
                cardSubtitle: "Two playlists side by side: what one has that the other lacks"
                cardIcon: "vcs-diff"
                visible: root.group === "explore" && root.showCompare
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.playlistDiffRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "statisticsCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Library Statistics"
                cardSubtitle: "Filesystem, library stats, and disk usage"
                cardIcon: "office-chart-bar"
                visible: root.group === "explore" && root.showStatistics
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.stickStatisticsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "deviceProfileCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Device Profile"
                readOnly: root.lockedByOther
                onReadOnlyClicked: root.explainLockRequested(root.libraryId)
                cardSubtitle: qsTr("View this stick's saved %1 player settings").arg(FormatLabels.rekordbox)
                cardIcon: "view-media-equalizer"
                visible: root.group === "explore" && root.showDeviceProfile
                enabled: root.restoreReason.length === 0 && root.hasRekordbox
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox ? "" : "No rekordbox library on this stick")
                onClicked: root.settingsRequested(root.label, root.rekordboxPath)
            }
            ActionCard {
                objectName: "stickPerformanceCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "USB Stick Performance"
                cardSubtitle: "Measure the stick the way a player reads it, per player generation"
                cardIcon: "speedometer"
                // The write test has nowhere to write on a read-only
                // stick, and half a benchmark is worse than none.
                readOnly: root.stickNotWritable
                readOnlyReason: root.stickReadOnly ? root.readOnlyNote : root.checkingNote
                readOnlyMarked: root.stickReadOnly
                onReadOnlyClicked: {
                    if (root.stickReadOnly) {
                        root.libraryHealthRequested(root.label, root.rekordboxPath, root.enginePath);
                    }
                }
                visible: root.group === "explore" && root.showPerformance
                enabled: root.jobReason("speedTest").length === 0
                disabledReason: root.jobReason("speedTest")
                onClicked: root.stickPerformanceRequested(root.label, root.rekordboxPath, root.enginePath,
                                                          root.mountPoint)
            }

            // ---- Sync
            ActionCard {
                objectName: "syncCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Sync Cue Points"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Syncs cue points between Pioneer and Denon libraries"
                cardIcon: "exchange-positions"
                visible: root.group === "sync" && root.showSync
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox && root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (!root.hasRekordbox && !root.hasEngine ? root.noLibraryReason : (!root.hasEngine ? "No Engine library on this stick to sync with" : "No rekordbox library on this stick to sync with"))
                onClicked: root.syncRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "rekordboxExportSyncCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox)
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: qsTr("Bring the %1 in line with the latest changes after a %2 export")
                    .arg(FormatLabels.engineDjLibrary).arg(FormatLabels.rekordbox)
                cardIcon: "document-import"
                visible: root.group === "sync" && root.showRekordboxExportSync
                enabled: root.restoreReason.length === 0
                disabledReason: root.restoreReason
                onClicked: root.rekordboxExportSyncRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "beatGridsWaveformsCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Beat Grids & Waveforms"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Copy rekordbox's beat grids and waveforms into the Engine library"
                cardIcon: "view-media-visualization"
                // Experimental (docs/experimental-features.md): it replaces
                // analysis a player made, and has not met one yet. The
                // visible binding replaces ActionCard's, which is where
                // the gate lives, so showBeatGrids restates it.
                experimental: true
                experimentalFeaturesEnabled: root.appSettingsController.experimentalFeaturesEnabled
                visible: root.group === "sync" && root.showBeatGrids
                enabled: root.restoreReason.length === 0
                disabledReason: root.restoreReason
                onClicked: root.beatGridsWaveformsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "metadataBackupCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                // In Sync, beside Sync Cue Points: it keeps the stick's cues,
                // ratings and comments in step with a copy on this
                // computer, and the Backup group is about whole sticks.
                cardTitle: "Metadata"
                cardSubtitle: "Keep a database of all your cues, ratings etc. on this computer"
                cardIcon: "document-save"
                // Not gated on the write lock: this only ever writes to
                // the local store, so another session editing the library
                // is no reason to refuse a copy of what is on it.
                visible: root.group === "sync" && root.showMetadataBackup
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.metadataBackupRequested(root.label, root.rekordboxPath, root.enginePath, root.libraryId)
            }
            ActionCard {
                objectName: "restoreMetadataCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Restore Metadata"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Put cues from this computer back on tracks that have lost them"
                cardIcon: "document-import"
                visible: root.group === "sync" && root.showRestoreMetadata
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.metadataRestoreRequested(root.label, root.rekordboxPath, root.enginePath, root.libraryId)
            }
            ActionCard {
                objectName: "createEngineLibraryCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Create Engine Library"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: qsTr("Build a new %1 from this stick's DeviceLibrary export").arg(FormatLabels.engineDjLibrary)
                cardIcon: "server-database"
                // Graduated 2026-11-19 (docs/experimental-features.md).
                visible: root.group === "sync" && root.showCreateEngine
                enabled: root.restoreReason.length === 0 && root.hasRekordbox
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox ? "" : "No rekordbox library on this stick to create it from")
                onClicked: root.engineLibraryCreatorRequested(root.label, root.rekordboxPath)
            }

            // ---- Backup
            // The full stick backup: making it, bringing the stick up to
            // date from a newer copy, putting it back, and the list of
            // them. These four used to sit on a Backups page of their own
            // behind one card here; the advisor's verdict that card
            // carried is now the first card's line.
            ActionCard {
                objectName: "fullStickBackupCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Full Stick Backup"
                readOnly: root.lockedByOther
                onReadOnlyClicked: root.explainLockRequested(root.libraryId)
                cardSubtitle: {
                    const pending = root.cuesPending ? " (checking cues)" : "";
                    if (root.scanningBackups) {
                        return "Scanning existing backups...";
                    }
                    if (root.notAllTakenText.length > 0) {
                        return root.notAllTakenText;
                    }
                    switch (root.adviceState) {
                    // Not urged to update where that may lose the newer library.
                    case "outdated": return root.advice.newerUnknown === true ? root.advice.detail + pending
                        : "Update the full stick backup: " + root.advice.detail + pending;
                    case "current": return "Full stick backup is up to date" + pending;
                    // Its backup is updated in place (#537).
                    case "behind-backup":
                    case "different-library": return root.advice.detail + " Backing up can replace the one in the backup. "
                        + "To keep both, give the new backup a new name." + pending;
                    default: return "Back up the whole stick into one file on this computer";
                    }
                }
                cardIcon: "archive-insert"
                // Graduated 2026-09-17 (docs/experimental-features.md), with
                // restoring and updating a stick from the backup.
                visible: root.group === "backup" && root.showFullStickBackup
                enabled: (root.hasRekordbox || root.hasEngine) && root.jobReason("backup").length === 0
                disabledReason: root.jobReason("backup").length > 0 ? root.jobReason("backup")
                    : root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason
                onClicked: root.fullStickBackupRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "updateStickCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Update Stick"
                readOnly: root.lockedByOther
                onReadOnlyClicked: root.explainLockRequested(root.libraryId)
                cardSubtitle: root.updateSource !== null ? root.updateSource.detail : ""
                cardSubtitleIcon: root.updateSource !== null && root.advice.diverged === true ? "dialog-warning" : ""
                cardIcon: "view-refresh"
                visible: root.group === "backup" && root.showUpdateStick
                enabled: root.updateSource !== null && root.updateSource.enoughSpace !== false
                    && root.jobReason("clone").length === 0 && root.updateSourceReason.length === 0
                disabledReason: root.jobReason("clone").length > 0 ? root.jobReason("clone")
                    : root.updateSourceReason.length > 0 ? root.updateSourceReason
                    : root.updateSource === null ? "Nothing to update it from" : "Not enough free space on this stick for the update"
                onClicked: {
                    if (root.updateSource.kind === "stick") {
                        root.cloneStickRequested(root.updateSource.label, root.updateSource.rekordboxPath,
                            root.updateSource.enginePath, root.mountPoint, root.label, true);
                    } else {
                        root.restoreStickBackupRequested(root.mountPoint, root.devicePath,
                            root.updateSource.backupPath, root.label);
                    }
                }
            }
            // A stick with a library: its own full backup put back, or
            // another. An empty stick: the disaster case, a blank
            // replacement drive. Always offered there, whether or not a
            // backup is known, and worded so it does not presuppose one:
            // "no-backups" is a real, common state. Not gated on
            // `mounted`: a stick fresh out of Format USB Stick is not
            // remounted, and the restore page mounts it itself.
            ActionCard {
                objectName: "restoreBackupCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Restore Backup"
                // A stick mounted read-only is the empty stick's reason
                // too; a stick with a library keeps the rule its Backups
                // page gave this card, the lock alone.
                readOnly: root.lockedByOther || (!root.hasKnownLibrary && root.stickNotWritable)
                readOnlyReason: !root.hasKnownLibrary && root.stickNotWritable ? root.writeBlockNote : root.lockNote
                readOnlyMarked: root.lockedByOther || root.stickReadOnly
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: root.notAllTakenText.length > 0 ? root.notAllTakenText
                    : root.restoreNotFinished
                    ? "Restore not finished: restore " + root.unfinishedRestore.backupName + " again to finish it"
                    : root.hasKnownLibrary
                    ? (root.currentArchivePath.length > 0
                        ? "Put this stick's full backup back onto it, or another one"
                        : "Put a full stick backup from this computer onto this stick")
                    : (root.adviceState === "restore"
                        ? "Restore " + root.advice.backupLabel + (root.advice.backupLacksCatalog === true
                            ? "'s music onto this stick, without its whole library" : "'s library onto this stick")
                        : (root.restoreHasSource
                            ? "No known stick backups yet. Browse for a backup file to restore"
                            : "No full stick backups on this computer yet"))
                cardSubtitleIcon: root.restoreNotFinished ? "dialog-warning" : ""
                cardIcon: "document-revert"
                visible: root.group === "backup" && root.showRestoreBackup
                enabled: root.restoreHasSource && (root.hasKnownLibrary || !root.thisRowBusy)
                    && root.jobReason("restore").length === 0
                disabledReason: root.jobReason("restore").length > 0 ? root.jobReason("restore")
                    : !root.restoreHasSource ? "No full stick backups on this computer"
                    : "Wait until the stick has finished mounting or ejecting"
                onClicked: root.restoreStickBackupRequested(root.mountPoint, root.devicePath,
                    root.hasKnownLibrary ? root.currentArchivePath
                                         : (root.adviceState === "restore" ? root.advice.backupPath : ""),
                    root.label)
            }
            ActionCard {
                // Not "manageBackupsCard": that is the no-stick pane's card
                // on the home, which lists every stick's backups.
                objectName: "stickManageBackupsCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Manage Backups"
                readOnly: root.lockedByOther
                onReadOnlyClicked: root.explainLockRequested(root.libraryId)
                cardSubtitle: "Browse and delete the full stick backups on this computer"
                cardIcon: "deep-history"
                // Not gated, like Full Stick Backup: it only browses and
                // deletes files on this computer, and Home's menu offers
                // it ungated too.
                visible: root.group === "backup" && root.showManageBackups
                enabled: root.restoreReason.length === 0
                disabledReason: root.restoreReason
                onClicked: root.manageBackupsRequested(root.label, root.currentArchivePath)
            }
            // Reads two sticks, writes neither: no lock and no write
            // protection stands in its way.
            ActionCard {
                objectName: "updateBackupStickCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Update Backup Stick"
                cardSubtitle: "Compare this stick with the USB stick it is backed up on"
                cardIcon: "exchange-positions"
                experimental: true
                experimentalFeaturesEnabled: root.appSettingsController.experimentalFeaturesEnabled
                visible: root.group === "backup" && root.showUpdateBackupStick
                enabled: root.restoreReason.length === 0
                disabledReason: root.restoreReason
                onClicked: root.updateBackupStickRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            // Copying another mounted stick's live library onto this
            // empty one, through a fresh backup of it.
            ActionCard {
                objectName: "createBackupStickCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Create Backup USB Stick"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                // One candidate: its sentence. Several: say so, and the
                // click asks which (cloneSourceDialog).
                readonly property bool severalSources: root.cloneSources.length > 1
                readonly property bool anySourceFits: root.cloneSources.some((source) => source.enoughSpace !== false)
                // Every stick to copy from waits for a backup or a restore
                // (#342): the first one's reason says which and until when.
                readonly property bool allSourcesBusy: root.cloneSources.length > 0
                    && root.cloneSources.every((source) => root.sourceReason(source).length > 0)
                cardSubtitle: severalSources
                    ? root.cloneSources.length + " sticks to copy from: "
                      + root.cloneSources.map((source) => source.label).join(", ") + "."
                    : (root.cloneSource !== null ? root.cloneSource.detail : "")
                cardIcon: "edit-copy"
                visible: root.group === "backup" && root.showCreateBackupStick
                // The source stick has to be mounted, which cloneSource
                // being non-null already implies (peers are only ever
                // mounted sticks).
                enabled: !root.thisRowBusy && root.cloneSource !== null && root.mounted && anySourceFits
                    && root.jobReason("clone").length === 0 && !allSourcesBusy
                disabledReason: root.jobReason("clone").length > 0 ? root.jobReason("clone")
                    : allSourcesBusy ? root.sourceReason(root.cloneSources[0]) : root.thisRowBusy ? "Wait until the stick has finished mounting or ejecting" : !root.mounted ? "Mount the stick first" : root.cloneSource === null ? "Plug in the stick to copy from" : "Not enough free space on this stick for the copy"
                onClicked: {
                    if (severalSources) {
                        cloneSourceDialog.open();
                    } else {
                        root.requestClone(root.cloneSource);
                    }
                }
            }
            ActionCard {
                objectName: "createLibrariesCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Create Libraries"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Put empty libraries on this stick, so that you can add music to it"
                cardIcon: "server-database"
                experimental: true
                experimentalFeaturesEnabled: root.appSettingsController.experimentalFeaturesEnabled
                visible: root.group === "backup" && root.showCreateLibraries
                enabled: !root.thisRowBusy && root.mounted && root.jobReason("clone").length === 0
                disabledReason: root.jobReason("clone").length > 0 ? root.jobReason("clone")
                    : root.thisRowBusy ? "Wait until the stick has finished mounting or ejecting" : "Mount the stick first"
                onClicked: root.librariesCreatorRequested(root.label, root.mountPoint)
            }
            ActionCard {
                objectName: "formatUsbCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Format USB Stick"
                cardSubtitle: "Erase and prepare this drive for CDJs, XDJs, and Denon Engine players"
                cardIcon: "edit-delete-shred"
                // The one action here that can permanently erase a drive,
                // so it keeps its own warnings and its type-to-confirm
                // dialog, and it is offered whether or not the stick has
                // a library: it is the action for a stick with nothing
                // recognizable on it yet.
                visible: root.group === "backup" && root.showFormat
                enabled: !root.mediaController.busy && root.jobReason("format").length === 0
                disabledReason: root.jobReason("format").length > 0 ? root.jobReason("format")
                    : "Wait until the current mount or eject has finished"
                onClicked: root.formatUsbRequested()
            }

            // ---- Maintain
            // The clean-up cards first: Clean Up Duplicates, the one most
            // people come for, leads.
            ActionCard {
                objectName: "cleanupCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Clean Up Duplicates"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Remove redundant copies, keep the best one"
                    + (root.hasOneLibrary ? " (also updates OneLibrary)" : "")
                cardIcon: "edit-clear-all"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.cleanupRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "duplicateCuesCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Cues on Duplicate Copies"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Copies of a track whose cues differ: level the cues and keep every copy"
                cardIcon: "edit-duplicate"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.duplicatesStatsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "strayCuesCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Clean Up Stray Cues"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Remove cues sitting at 0:00, almost always accidental"
                cardIcon: "draw-eraser"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.junkCueCleanupRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "alignCuesCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Align Cue Points"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: "Find cue points a little off the beat grid, and move them onto it"
                cardIcon: "edit-find"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: root.restoreReason.length === 0 && (root.hasRekordbox || root.hasEngine)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason)
                onClicked: root.alignCuePointsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "recordingsCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Clean Up Recordings"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: root.recordingsSubtitle
                cardIcon: "media-record"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: root.restoreReason.length === 0 && ((root.hasRekordbox || root.hasEngine) && root.recordingCount > 0)
                disabledReason: root.restoreReason.length > 0 ? root.restoreReason : (!(root.hasRekordbox || root.hasEngine) ? root.noLibraryReason : "No recordings on this stick")
                onClicked: root.recordingsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "orphanedFilesCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Free Up Space"
                readOnly: root.lockedByOther || root.stickNotWritable
                readOnlyReason: root.writeBlockNote
                readOnlyMarked: root.writeBlockMarked
                onReadOnlyClicked: root.explainWriteBlock()
                cardSubtitle: root.orphanedSummary.length > 0
                    ? root.orphanedSummary + " to delete"
                    : "Nothing to delete right now: no orphaned files, no backups from earlier saves"
                cardIcon: "edit-delete"
                visible: root.group === "maintain" && root.showCleanUp
                enabled: (root.hasRekordbox || root.hasEngine) && root.orphanedSummary.length > 0
                    && root.jobReason("freeUp").length === 0
                disabledReason: root.jobReason("freeUp").length > 0 ? root.jobReason("freeUp")
                    : !(root.hasRekordbox || root.hasEngine) ? root.noLibraryReason
                    : "No orphaned files and no backups from earlier saves"
                onClicked: root.pendingDeletionsRequested(root.label, root.rekordboxPath, root.enginePath)
            }
            ActionCard {
                objectName: "libraryHealthCard"
                large: root.large
                Layout.preferredWidth: grid.cellWidth
                Layout.maximumWidth: grid.cellWidth
                Layout.fillHeight: true
                cardTitle: "Library Health"
                // Not read-only on a read-only stick: this is where that
                // stick's repair lives.
                readOnly: root.lockedByOther
                onReadOnlyClicked: root.explainLockRequested(root.libraryId)
                cardSubtitle: "Find rows whose file is missing and repair or clean them up"
                cardIcon: "kt-check-data"
                visible: root.group === "maintain" && root.showLibraryHealth
                enabled: (root.hasRekordbox || root.hasEngine) && root.jobReason("repair").length === 0
                disabledReason: root.jobReason("repair").length > 0 ? root.jobReason("repair")
                    : root.hasRekordbox || root.hasEngine ? "" : root.noLibraryReason
                onClicked: root.libraryHealthRequested(root.label, root.rekordboxPath, root.enginePath)
            }
        }
    }
}
