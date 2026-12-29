// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Manage Backups: the full stick backups on this computer. Each one says
// which stick it came from, how old and how big it is and what library it
// holds; it can be browsed (without unpacking it) or deleted. Reached from
// a stick's Backups page -- that stick's backup is listed first -- and
// from Home's menu, with no stick at all.
//
// Restore lives here too, because this is where people look for it. The
// other ways in are all conditional -- the stick list's card only shows
// while no stick is plugged in, the per-stick card only for a stick with
// no library on it, and the Backups hub's Update Stick only when a newer
// copy is already known -- so a stick that is plugged in, has a library
// and has no newer backup offered no visible route at all. That is
// exactly the case where someone wants to put a backup back.
Page {
    id: root
    // A FullBackupsController; a plain object in the tests.
    required property var controller
    // The stick this was opened for, if any.
    property string stickLabel: ""
    // The archive the stick advisor matched to that stick; listed first.
    property string currentArchivePath: ""
    // For which archives are open as browsed libraries right now.
    property var mediaController: null
    // The backup folder (app settings). Handed to the controller here, after
    // the current archive, rather than bound on the controller where it is
    // created: a folder set first starts a listing that does not know this
    // stick's archive yet, and the second listing that follows reorders
    // the list under the user.
    property string backupDirectory: ""
    onBackupDirectoryChanged: {
        if (root.configured) {
            root.controller.backupDirectory = root.backupDirectory;
        }
    }
    property bool configured: false
    // Whether a listing has come back yet. Until one has, nothing has been
    // counted, and the summary names the folder without a number: "0
    // backups, 0 B" under the scanning overlay was a zero nobody counted.
    // A later listing keeps showing the last real count meanwhile.
    readonly property bool listing: root.controller.listing === true
    property bool listedOnce: false
    onListingChanged: {
        if (!root.listing) {
            root.listedOnce = true;
        }
    }
    readonly property bool countKnown: !root.listing || root.listedOnce
    signal browseRequested(string archivePath)
    // The archive to write, and the drive to write it onto if one is an
    // obvious match. Both are only a starting point: the restore page
    // lists every drive and every backup, and any of them can be chosen.
    signal restoreRequested(string archivePath, string mountPoint, string label)
    // What refreshOpenArchives last found, kept here as well as on the
    // controller: the rows bind to this, which changes exactly when the
    // page recomputes it.
    property var openArchives: []

    // The drive this backup most likely belongs on, if it is plugged in.
    //
    // A backup records the identifier of the stick it came from, and a
    // detected stick reports the same value as its libraryId (see
    // StickIdentity: the two are defined to agree), so the right default
    // is the stick this backup was taken from. Failing that, the stick
    // this page was opened for. Failing that, nothing -- better to let
    // the restore page ask than to aim a whole-drive write at a guess.
    //
    // Folder libraries and open backups are never offered: neither is a
    // drive that can be written.
    function defaultTargetFor(backup) {
        var model = root.mediaController ? root.mediaController.sticks : null;
        if (model === null || model === undefined) {
            return {mountPoint: "", label: ""};
        }
        var count = model.length !== undefined ? model.length : model.rowCount();
        var fallback = null;
        for (var i = 0; i < count; ++i) {
            var row = model.length !== undefined ? model[i] : model.get(i);
            if (row.isFolder || row.isBrowsedBackup || row.mounted === false) {
                continue;
            }
            if (backup.identifier && backup.identifier.length > 0 && row.libraryId === backup.identifier) {
                return {mountPoint: row.mountPoint, label: row.label};
            }
            if (fallback === null && root.stickLabel.length > 0 && row.label === root.stickLabel) {
                fallback = {mountPoint: row.mountPoint, label: row.label};
            }
        }
        return fallback !== null ? fallback : {mountPoint: "", label: ""};
    }

    function refreshOpenArchives() {
        var open = [];
        var model = root.mediaController ? root.mediaController.sticks : null;
        if (model !== null && model !== undefined) {
            var count = model.length !== undefined ? model.length : model.rowCount();
            for (var i = 0; i < count; ++i) {
                var row = model.length !== undefined ? model[i] : model.get(i);
                if (row.isBrowsedBackup) {
                    var archive = root.controller.browsedArchiveFor(row.mountPoint);
                    if (archive.length > 0) {
                        open.push(archive);
                    }
                }
            }
        }
        root.openArchives = open;
        root.controller.openArchivePaths = open;
    }

    // The controller lists the folder as soon as it has one, so that is
    // given last: one listing, already knowing this stick's archive. Nothing
    // is pushed on top of this page -- Browse leaves it for Home -- so there
    // is no coming back to a stale list.
    Component.onCompleted: {
        root.controller.currentArchivePath = root.currentArchivePath;
        root.refreshOpenArchives();
        if (root.backupDirectory.length > 0) {
            root.controller.backupDirectory = root.backupDirectory;
        }
        root.configured = true;
    }

    readonly property var statusNames: ({
        "partial-cancelled": "Incomplete: cancelled and kept; the next backup continues from there",
        "partial-skipped": "Incomplete: some files could not be read",
    })

    function incompleteText(backup) {
        if (backup.status === "partial-conflict" || backup.status === "partial-db-too-large") {
            return "Incomplete. " + Theme.libraryNotReadText(backup.status, backup.libraries);
        }
        return root.statusNames[backup.status] || "Incomplete";
    }

    // "today", "yesterday", "5 days ago", "3 weeks ago", "4 months ago".
    function age(iso) {
        if (!iso || iso.length === 0) {
            return "at an unknown time";
        }
        var then = new Date(iso);
        var now = new Date();
        var startOfToday = new Date(now.getFullYear(), now.getMonth(), now.getDate());
        var startOfThen = new Date(then.getFullYear(), then.getMonth(), then.getDate());
        var days = Math.round((startOfToday - startOfThen) / 86400000);
        if (days <= 0) return "today";
        if (days === 1) return "yesterday";
        if (days < 14) return days + " days ago";
        if (days < 60) return Math.round(days / 7) + " weeks ago";
        if (days < 730) return Math.round(days / 30) + " months ago";
        return Math.round(days / 365) + " years ago";
    }
    function exactDate(iso) {
        return iso && iso.length > 0 ? new Date(iso).toLocaleString(Qt.locale(), "d MMM yyyy, HH:mm") : "";
    }
    function details(backup) {
        var parts = ["Backed up " + root.age(backup.createdAt), Theme.humanBytes(backup.bytes)];
        if (backup.trackCount >= 0) {
            parts.push(backup.trackCount.toLocaleString(Qt.locale(), "f", 0) + " tracks");
        }
        if (backup.playlistCount >= 0) {
            parts.push(backup.playlistCount.toLocaleString(Qt.locale(), "f", 0) + " playlists");
        }
        // What vacuuming would reclaim (SQLite free pages plus dead space
        // in the archive), next to the size; only said when there is
        // something to gain.
        if (backup.vacuumReclaimableBytes > 0) {
            parts.push(Theme.humanBytes(backup.vacuumReclaimableBytes) + " free by vacuuming");
        }
        return parts.join("  ·  ");
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else -- see StickBackupPage.qml's header.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            BackBreadcrumb {
                stack: root.StackView.view
                // Opened from a stick's Backup group it names the stick;
                // opened from Home's menu it names none, since it is then
                // about every stick's backups.
                stickLabel: root.stickLabel
                title: "Manage Backups"
                backEnabled: root.controller.deleting !== true && root.controller.vacuuming !== true
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            // A delete or a vacuum only; the listing has the overlay below.
            SeabassBusyIndicator {
                visible: root.controller.deleting === true || root.controller.vacuuming === true
                running: visible
                implicitWidth: 24
                implicitHeight: 24
            }
        }
    }

    MessageDialog {
        id: confirmVacuumDialog
        objectName: "confirmVacuumDialog"
        property var backup: ({})
        title: "Vacuum This Backup?"
        // The file by name, and what it should give back, since that is
        // what is being asked for.
        headline: "This compacts the databases in " + Theme.backupTitle(confirmVacuumDialog.backup.fileName || "")
            + " (" + Theme.humanBytes(confirmVacuumDialog.backup.bytes) + ")"
            + " and should reclaim about " + Theme.humanBytes(confirmVacuumDialog.backup.vacuumReclaimableBytes || 0) + "."
        detailText: "A new archive is written and verified first, and only then replaces the old one, so the backup stays valid throughout. The stick itself is not touched."
        acceptText: "Vacuum"
        onAccepted: root.controller.vacuumBackup(confirmVacuumDialog.backup.listedPath)
    }

    MessageDialog {
        id: confirmDeleteDialog
        objectName: "confirmDeleteDialog"
        property var backup: ({})
        severity: SeabassDialog.Warning
        destructive: true
        title: "Delete This Backup?"
        // The file by name, since that is what goes; the stick only when it
        // is called something else.
        headline: "This permanently deletes " + Theme.backupTitle(confirmDeleteDialog.backup.fileName || "")
            + " (" + Theme.humanBytes(confirmDeleteDialog.backup.bytes) + ")"
            + (confirmDeleteDialog.backup.label && confirmDeleteDialog.backup.label.length > 0
               && confirmDeleteDialog.backup.label !== Theme.backupTitle(confirmDeleteDialog.backup.fileName || "")
                ? ", a full backup of " + confirmDeleteDialog.backup.label : "")
            + ", from this computer."
        detailText: "The stick itself is not touched. Once deleted, the next backup of that stick copies the whole stick again."
        acceptText: "Delete"
        onAccepted: root.controller.deleteBackup(confirmDeleteDialog.backup.listedPath,
                                                 confirmDeleteDialog.backup.stamp || "")
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: 8

        Label {
            textFormat: Text.PlainText
            objectName: "errorLabel"
            visible: text.length > 0
            text: root.controller.errorMessage || ""
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            objectName: "statusLabel"
            visible: text.length > 0
            text: root.controller.statusMessage || ""
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            objectName: "summaryLabel"
            text: root.countKnown
                ? backupsList.count + (backupsList.count === 1 ? " backup, " : " backups, ")
                  + Theme.humanBytes(root.controller.totalBytes) + " in " + root.controller.backupDirectory
                : "Backups in " + root.controller.backupDirectory
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        ListView {
            id: backupsList
            objectName: "backupsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            // Not draggable when everything already fits.
            interactive: contentHeight > height
            bottomMargin: Theme.pageEndCushion
            clip: true
            ScrollBar.vertical: BigScrollBar {}
            spacing: 8
            model: root.controller.backups

            delegate: Rectangle {
                id: backupRow
                required property var modelData
                required property int index
                readonly property bool readable: modelData.error.length === 0
                readonly property bool open: root.openArchives.indexOf(modelData.archivePath) >= 0
                objectName: "backupRow" + index
                width: ListView.view.width
                implicitHeight: rowContent.implicitHeight + 24
                radius: Theme.cornerRadius
                color: Theme.surface
                border.width: 1
                border.color: modelData.isCurrentStick ? Theme.accent : Theme.border

                // The icon, the text and the buttons beside each other, or the
                // buttons below the text where that would have no room (#616).
                RowLayout {
                    id: rowContent
                    objectName: "backupRowContent"
                    readonly property bool fits: rowContent.width >= Theme.iconSizeLarge + backupActions.oneLineWidth
                        + 2 * spacing + Theme.scaled(280)
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 12

                    SeabassIcon {
                        Layout.alignment: Qt.AlignTop
                        iconName: backupRow.readable ? "archive-insert" : "dialog-warning"
                        size: Theme.iconSizeLarge
                        color: backupRow.readable ? Theme.text : Theme.warnIcon
                    }

                    // The columns alone change: a row and a column set one after
                    // the other are for a moment another item's cell.
                    GridLayout {
                        Layout.fillWidth: true
                        columns: rowContent.fits ? 2 : 1
                        columnSpacing: 12
                        rowSpacing: Theme.tightSpacing

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            RowLayout {
                                spacing: 8
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "backupTitle"
                                    // The file is what is being picked, so it is the
                                    // title: two backups of one stick (or a copy
                                    // renamed for a new round) share a stick name
                                    // and used to show as two identical rows.
                                    text: Theme.backupTitle(backupRow.modelData.fileName)
                                    font.bold: true
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: Math.min(Math.ceil(implicitWidth), Theme.snap(rowContent.width * 0.5))
                                }
                                // The name someone gave this backup, beside the
                                // stick it came from rather than instead of it:
                                // "before the Berlin gig" says which backup,
                                // the label says which stick, and a list of
                                // names alone makes the second unanswerable.
                                // The stick it came from, when that is not
                                // already what the file is called.
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "backupStickLabel"
                                    visible: backupRow.readable && backupRow.modelData.label.length > 0
                                             && backupRow.modelData.label !== Theme.backupTitle(backupRow.modelData.fileName)
                                    text: "from " + backupRow.modelData.label
                                    color: Theme.textMuted
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: Math.min(Math.ceil(implicitWidth), rowContent.width * 0.3)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "backupName"
                                    visible: backupRow.readable
                                             && backupRow.modelData.name !== undefined
                                             && backupRow.modelData.name.length > 0
                                    text: backupRow.modelData.name === undefined ? "" : backupRow.modelData.name
                                    color: Theme.textMuted
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: Math.min(Math.ceil(implicitWidth), rowContent.width * 0.3)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "currentStickBadge"
                                    visible: backupRow.modelData.isCurrentStick
                                    text: "This stick"
                                    color: Theme.accent
                                    font.pointSize: Theme.fontSmall
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    visible: backupRow.open
                                    text: "Open on Home"
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                }
                                Item { Layout.fillWidth: true }
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupDetails"
                                visible: backupRow.readable
                                text: root.details(backupRow.modelData)
                                color: Theme.textMuted
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                                HoverHandler { id: detailsHover }
                                ToolTip.visible: detailsHover.hovered
                                ToolTip.text: root.exactDate(backupRow.modelData.createdAt) + "\n" + backupRow.modelData.archivePath
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupEmergencyCopy"
                                visible: backupRow.readable && backupRow.modelData.sourceReadOnly === true
                                text: "Emergency copy: read off this stick while its filesystem was damaged. "
                                    + "Restore it only as a last resort."
                                color: Theme.warnIcon
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupStatus"
                                visible: backupRow.readable && backupRow.modelData.status !== "complete"
                                readonly property bool libraryWhole: backupRow.modelData.status === "update-unfinished"
                                text: libraryWhole ? Theme.unfinishedUpdateText(backupRow.modelData.libraryFrom)
                                                   : root.incompleteText(backupRow.modelData)
                                color: libraryWhole ? Theme.textMuted : Theme.warnIcon
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            // Something to reclaim, but never vacuumed: a
                            // write-protected backup (the release rig's
                            // references) or one reached through a link.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupVacuumRefusal"
                                visible: backupRow.readable && (backupRow.modelData.vacuumRefusal || "").length > 0
                                         && (backupRow.modelData.deleteRefusal || "").length === 0
                                text: backupRow.modelData.vacuumRefusal || ""
                                color: Theme.warnIcon
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            // Readable or not: a write-protected backup, or a
                            // link, is not deleted from here. Names vacuuming
                            // as well when that is refused too.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupDeleteRefusal"
                                visible: text.length > 0
                                text: backupRow.modelData.deleteRefusal || ""
                                color: Theme.warnIcon
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "backupError"
                                visible: !backupRow.readable
                                // A newer Seabass's backup is whole: its own
                                // sentence, not "Cannot be read", and not in
                                // the colour of damage.
                                text: (backupRow.modelData.newerVersion === true
                                           ? backupRow.modelData.error
                                           : "Cannot be read: " + backupRow.modelData.error)
                                      + "  ·  " + Theme.humanBytes(backupRow.modelData.bytes)
                                color: backupRow.modelData.newerVersion === true ? Theme.warnIcon : Theme.danger
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                        }

                        WrappingRow {
                            id: backupActions
                            objectName: "backupActions"
                            Layout.fillWidth: !rowContent.fits
                            Layout.preferredWidth: rowContent.fits ? oneLineWidth : 0
                            Layout.alignment: Qt.AlignVCenter
                            spacing: 12
                            Button {
                                objectName: "browseButton"
                                height: backupActions.lineHeight
                                text: "Browse"
                                enabled: backupRow.readable && root.controller.deleting !== true
                                         && root.controller.vacuuming !== true
                                ToolTip.visible: hovered
                                ToolTip.text: "Open this backup in Browse Library, without unpacking it. Read-only; it also stays on the Home page like a stick."
                                onClicked: root.browseRequested(backupRow.modelData.listedPath)
                            }
                            Button {
                                objectName: "historyButton"
                                height: backupActions.lineHeight
                                text: "History"
                                enabled: backupRow.readable && root.controller.deleting !== true
                                         && root.controller.vacuuming !== true
                                ToolTip.visible: hovered
                                ToolTip.text: backupRow.readable
                                    ? "Open a text file listing every update this backup has had"
                                    : "This backup cannot be read, so its history cannot be shown"
                                onClicked: root.controller.openChangelog(backupRow.modelData.archivePath)
                            }
                            Button {
                                objectName: "restoreButton"
                                height: backupActions.lineHeight
                                text: "Restore…"
                                icon.source: Theme.iconUrl("document-revert")
                                enabled: backupRow.readable && root.controller.deleting !== true
                                         && root.controller.vacuuming !== true
                                ToolTip.visible: hovered
                                ToolTip.text: backupRow.readable
                                    ? "Write this backup onto a drive. The next page shows exactly what it would do first."
                                    : "This backup cannot be read, so there is nothing to restore from it"
                                onClicked: {
                                    var target = root.defaultTargetFor(backupRow.modelData);
                                    root.restoreRequested(backupRow.modelData.archivePath, target.mountPoint, target.label);
                                }
                            }
                            // Offered only where vacuuming gains something: the
                            // row says the reclaimable space, and this appears when
                            // it is more than nothing.
                            Button {
                                objectName: "vacuumButton"
                                height: backupActions.lineHeight
                                text: "Vacuum…"
                                icon.source: Theme.iconUrl("edit-clear")
                                visible: backupRow.readable && backupRow.modelData.vacuumReclaimableBytes > 0
                                         && (backupRow.modelData.vacuumRefusal || "").length === 0
                                enabled: backupRow.readable && root.controller.deleting !== true
                                         && root.controller.vacuuming !== true && !backupRow.open
                                ToolTip.visible: hovered
                                ToolTip.text: backupRow.open
                                    ? "Open for browsing: close it on the Home page first"
                                    : "Compact the databases inside this backup, so it takes less room. A new archive is written and verified before the old one is replaced; the stick is not touched."
                                onClicked: {
                                    confirmVacuumDialog.backup = backupRow.modelData;
                                    confirmVacuumDialog.open();
                                }
                            }
                            Button {
                                objectName: "deleteButton"
                                height: backupActions.lineHeight
                                text: "Delete…"
                                icon.source: Theme.iconUrl("edit-delete")
                                enabled: root.controller.deleting !== true && root.controller.vacuuming !== true
                                         && !backupRow.open && (backupRow.modelData.deleteRefusal || "").length === 0
                                ToolTip.visible: hovered
                                ToolTip.text: backupRow.open ? "Open for browsing: close it on the Home page first"
                                                             : "Delete this backup from this computer"
                                onClicked: {
                                    confirmDeleteDialog.backup = backupRow.modelData;
                                    confirmDeleteDialog.open();
                                }
                            }
                        }
                    }
                }
            }

            EmptyState {
                objectName: "emptyLabel"
                visible: backupsList.count === 0 && root.controller.listing !== true
                iconName: "backup"
                text: "No full stick backups yet."
                detail: "Make one from a stick's Backups page: Full Stick Backup."
            }
        }
    }

    // The folder is read in the background (every archive's manifest,
    // which on a slow disk takes a while); until it lands the list is
    // empty or stale, so the page says what it is doing the way Match
    // Duplicate Cues does rather than a spinner in the corner.
    BusyOverlay {
        objectName: "scanOverlay"
        anchors.fill: parent
        busy: root.controller.listing === true
        label: "Scanning existing backups..."
    }
}
