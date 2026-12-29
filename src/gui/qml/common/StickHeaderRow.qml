// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The selected stick at the top of the home screen's pane: its icon,
// name, path and size, which catalogs are on it, the eject or mount
// button, and the line that says what to do with a stick that has no
// library. This is the row every stick in the old home list carried,
// moved out whole so the rail layout can show it once, for the stick the
// rail has selected; what it shows and does has not changed.
Rectangle {
    id: root
    // The stick model's row: label, mountPoint, devicePath, mounted,
    // hasRekordbox, hasEngine, hasOneLibrary, rekordboxPath, enginePath,
    // isSdCard, isFolder, isBrowsedBackup, libraryId, safeToUnplug,
    // readOnly, syncNeeded, engineUpdate and, when the locator could read
    // it, capacityBytes.
    required property var row
    required property var mediaController
    required property var playbackController
    // What the backup advisor found for this stick, for the no-library
    // line: the advice object, its state, and the other mounted stick
    // whose library could be copied onto this one (null when none).
    property var advice: null
    property var cloneSource: null
    property string adviceState: ""
    // In flight (mount, unmount, or an automatic mount) via this row's
    // own devicePath, not the app-wide busy flag, which disabled every
    // other row's button too. Worked out here unless the page says.
    // The edit-lock registry (EditSessionRegistry; a fake in tests), or
    // null: no backup or restore is then ever seen on the stick.
    property var editRegistry: null
    // A backup or a restore has this stick (#342): "backup", "restore"
    // (onto it), "restore-source" (from it), "backup-archive" (another
    // stick's backup is written to it, #371) or "clone" (another stick's
    // library is copied onto it), and the badge says so.
    // Eject waits for it, saying why (EditSessionRegistry.jobRefusal).
    readonly property string stickJob: {
        const reg = root.editRegistry;
        if (!root.hasRow || reg === null || reg === undefined || typeof reg.stickJobKind !== "function") {
            return "";
        }
        // Read again whenever a job's hold comes or goes.
        const holds = reg.writesRunning + (reg.stickJobRunning ? 1 : 0);
        return holds >= 0 ? reg.stickJobKind(String(root.row.libraryId || ""), root.mountPoint) : "";
    }
    // Any other hold on the stick waits too (#371): a clone, a speed test,
    // a recording being kept, a format, a repair, a save. The sentence the
    // eject itself is refused with (EditSessionRegistry.ejectRefusal).
    readonly property string ejectRefusal: {
        const reg = root.editRegistry;
        // A copy's hold is among the others below.
        if (root.stickJob.length > 0 && root.stickJob !== "clone") {
            return reg.jobRefusal(String(root.row.libraryId || ""), "eject", root.mountPoint);
        }
        if (!root.hasRow || reg === null || reg === undefined || typeof reg.ejectRefusal !== "function"
                || root.mountPoint.length === 0) {
            return "";
        }
        // Read again whenever a hold or a write comes or goes.
        const holds = (reg.heldLibraries || 0) + (reg.writesRunning || 0);
        return holds > 0 ? reg.ejectRefusal(root.mountPoint) : "";
    }
    readonly property bool ejectWaits: root.mounted && root.ejectRefusal.length > 0
    // What the eject button says on hover.
    readonly property string ejectToolTip: root.mounted && root.ejectRefusal.length > 0 ? root.ejectRefusal
        : root.mounted ? "Eject " + root.label : "Mount " + root.label
    property bool thisRowBusy: root.mediaController.busy
        && root.mediaController.busyDevicePath === root.devicePath

    // An eject of this row's stick that has run longer than slowEjectMs
    // says what is going on (files are closed in the background and the
    // unmount waits for them). Set small by the test.
    property int slowEjectMs: 2000
    readonly property bool ejecting: root.thisRowBusy && root.mediaController.busyIsUnmount === true
    property bool ejectIsSlow: false
    onEjectingChanged: root.ejectIsSlow = false

    Timer {
        interval: root.slowEjectMs
        running: root.ejecting && !root.ejectIsSlow
        onTriggered: root.ejectIsSlow = true
    }

    // A folder row cannot be closed from here alone: the page first has
    // to let go of the folder's edit session, and refuses while that has
    // unsaved changes (StickListPage.releaseOpenedFolder).
    signal closeFolderRequested(string mountPoint)
    // The "Sync Needed" badge: the player will offer to import the
    // rekordbox library over the Engine one, and Sync Cue Points is where
    // a save settles that.
    signal syncRequested(string stickLabel, string rekordboxPath, string enginePath)
    // The same badge when rekordbox changed tracks, playlists or ratings
    // Engine has not caught up with (engineUpdate "library"): Sync after
    // Rekordbox Export is where that is settled.
    signal rekordboxExportSyncRequested(string stickLabel, string rekordboxPath, string enginePath)
    // The "Writes slowly" badge: USB Stick Performance is where the stick's
    // speed is measured and its wear checked.
    signal stickPerformanceRequested(string stickLabel, string rekordboxPath, string enginePath, string mountPoint)
    // The trouble badge's click.
    signal libraryHealthRequested(string stickLabel, string rekordboxPath, string enginePath)

    // How far the stick's name sits from this row's left edge, so the
    // pane can put its group heading and cards on the same line: read off
    // the margin, the icon and the gap that place the name.
    readonly property real textInset: contentColumn.anchors.leftMargin + stickIcon.size + rowContent.spacing

    // ---- The row, read defensively: a fake row may lack a role, and the
    // pane has no row at all while no stick is selected.
    readonly property bool hasRow: root.row !== null && root.row !== undefined
    readonly property string label: root.hasRow ? String(root.row.label || "") : ""
    readonly property string mountPoint: root.hasRow ? String(root.row.mountPoint || "") : ""
    readonly property string devicePath: root.hasRow ? String(root.row.devicePath || "") : ""
    readonly property bool mounted: root.hasRow && root.row.mounted === true
    readonly property bool hasRekordbox: root.hasRow && root.row.hasRekordbox === true
    readonly property bool hasEngine: root.hasRow && root.row.hasEngine === true
    // It has not answered since it came: what is on it is not known.
    readonly property bool unanswered: root.hasRow && root.row.unanswered === true
    readonly property bool hasOneLibrary: root.hasRow && root.row.hasOneLibrary === true
    readonly property bool syncNeeded: root.hasRow && root.row.syncNeeded === true
    // "", "cues" or "library": DetectedStickListModel's
    // EngineUpdateRole.
    readonly property string engineUpdate: root.hasRow ? String(root.row.engineUpdate || "") : ""
    readonly property bool libraryNeedsSync: root.engineUpdate === "library"
    // Saves in this port lately write at half its usual speed or less:
    // DetectedStickListModel's SlowWriteRole, with nowMBps, wasMBps,
    // untilMonth and, when another port still writes fast, otherMBps.
    readonly property var slowWrite: root.hasRow && root.row.slowWrite && root.row.slowWrite.nowMBps !== undefined
        ? root.row.slowWrite : null
    readonly property string slowWriteTooltip: {
        if (!root.slowWrite) {
            return "";
        }
        const w = root.slowWrite;
        // No month (a baseline whose date did not parse): no "until".
        const until = w.untilMonth ? "until " + w.untilMonth + " it wrote " : "it used to write ";
        let text = "In this port it now writes about " + Number(w.nowMBps).toFixed(1) + " MB/s; " + until
            + Number(w.wasMBps).toFixed(1) + " MB/s here.";
        if (w.otherMBps !== undefined) {
            // The fastest of however many other ports, so "another", not "the other".
            text += "\n\nIn another port on this computer it still wrote " + Number(w.otherMBps).toFixed(1)
                + " MB/s, so the port may be the cause: try the stick there first.";
        }
        text += "\n\nSlow in every port? A stick that stays this slow is often wearing out: saves take longer, "
            + "and it may start to lose files. Back it up, and think about moving the library to a new stick."
            + "\n\nClick to open USB Stick Performance.";
        return text;
    }
    // A slow stick or port the user can do something about (#351): the same
    // role holds it when the stick is not slower than it was, with
    // advice "slowStick", "usbTwoStick" or "slowPort" and adviceMBps.
    readonly property string speedAdvice: root.hasRow && root.row.slowWrite && root.row.slowWrite.advice !== undefined
        && root.slowWrite === null ? String(root.row.slowWrite.advice) : ""
    readonly property string speedAdviceLabel: root.speedAdvice === "slowStick" ? "Slow stick"
        : root.speedAdvice === "usbTwoStick" ? "USB 2 stick" : root.speedAdvice === "slowPort" ? "Slow port" : ""
    readonly property string speedAdviceTooltip: {
        const mbps = root.hasRow && root.row.slowWrite && root.row.slowWrite.adviceMBps !== undefined
            ? Number(root.row.slowWrite.adviceMBps).toFixed(0) : "";
        if (root.speedAdvice === "slowStick") {
            return "This stick writes about " + mbps + " MB/s, so saves and backups onto it take long. A faster stick helps."
                + "\n\nClick to open USB Stick Performance.";
        }
        if (root.speedAdvice === "usbTwoStick") {
            return "This is a USB 2 stick and writes about " + mbps + " MB/s, so saves and backups onto it take long. "
                + "A USB 3 stick can be much faster on this computer.\n\nClick to open USB Stick Performance.";
        }
        if (root.speedAdvice === "slowPort") {
            return "Connected at USB 2 speed. Another port on this computer is faster."
                + "\n\nClick to open USB Stick Performance.";
        }
        return "";
    }
    readonly property bool isSdCard: root.hasRow && root.row.isSdCard === true
    // "", "switch", "filesystem" or "worn": DetectedStickListModel's
    // TroubleRole (#364).
    readonly property string trouble: root.mounted && root.hasRow ? String(root.row.trouble || "") : ""
    readonly property string troubleTooltip: {
        if (root.trouble === "switch") {
            return "This card is write-protected. Slide the lock switch on the card or its adapter, "
                + "then put it in again. If it stays write-protected with the switch open, the card is probably "
                + "worn out: back it up and use a new one.";
        }
        if (root.trouble === "filesystem") {
            return "This stick cannot be written to. Its filesystem may be damaged, for example because it was "
                + "pulled out too early. Back it up, then let Library Health check it."
                + "\n\nClick to open Library Health.";
        }
        if (root.trouble === "worn") {
            return "This stick is probably worn out. Don't take it to a gig: back it up now, while it can still be "
                + "read, and copy your music to a new stick."
                + (root.row.readOnly === true ? " If it has a lock switch, look at that first." : "")
                + "\n\nClick to open Library Health.";
        }
        return "";
    }
    readonly property bool isFolder: root.hasRow && root.row.isFolder === true
    readonly property bool safeToUnplug: root.hasRow && root.row.safeToUnplug === true
    // Hidden rather than shown as "0 B" when the locator could not read
    // a capacity, which happens for a drive with no partition table.
    readonly property real capacityBytes: root.hasRow && root.row.capacityBytes ? Number(root.row.capacityBytes) : 0
    // Free space on the stick, 0/0 while it is not known (not mounted).
    readonly property real freeBytes: root.hasRow && root.row.freeBytes ? Number(root.row.freeBytes) : 0
    readonly property real totalBytes: root.hasRow && root.row.totalBytes ? Number(root.row.totalBytes) : 0
    readonly property bool hasKnownLibrary: root.hasRekordbox || root.hasEngine

    // One size for the icons in this row, the header's size.
    readonly property int buttonIconSize: Math.round(Theme.scaled(22))

    implicitHeight: contentColumn.implicitHeight + 2 * Theme.cardPadding
    color: Theme.surface
    border.color: Theme.border
    radius: Theme.cornerRadius

    ColumnLayout {
        id: contentColumn
        anchors.fill: parent
        anchors.margins: Theme.cardPadding
        spacing: Theme.tightSpacing

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.rowSpacing

            // A plain Item + explicit MouseArea, not an ItemDelegate:
            // ItemDelegate's own hover/press background isn't reliably
            // gated by `enabled` in this KDE-Breeze/Material style mashup
            // (`enabled: !mounted` still left the row hover-highlighting
            // and accepting clicks once mounted). ScanPage.qml's track
            // rows settled on this same Rectangle+MouseArea sidestep.
            Item {
                Layout.fillWidth: true
                implicitHeight: rowContent.implicitHeight

                Rectangle {
                    objectName: "mountRowShade"
                    anchors.fill: parent
                    anchors.margins: -Theme.tightSpacing
                    radius: Theme.cornerRadius
                    visible: !root.mounted
                    color: rowMouseArea.pressed ? Theme.rowPressed
                        : rowHover.hovered ? Theme.rowHover
                        : "transparent"
                }

                // The row's hover, for its shade and its tooltip. Not the
                // MouseArea's own: under org.kde.desktop a Label carries a
                // HoverHandler of its own, and the MouseArea under the
                // stick's name never hears the pointer arrive.
                HoverHandler {
                    id: rowHover
                    enabled: !root.mounted && !root.thisRowBusy
                }

                MouseArea {
                    id: rowMouseArea
                    objectName: "mountRowArea"
                    anchors.fill: parent
                    // Not gated on the whole app being busy: mountStick()
                    // queues behind whatever else is running, so only this
                    // row's own task disables it.
                    enabled: !root.mounted && !root.thisRowBusy
                    hoverEnabled: !root.mounted && !root.thisRowBusy
                    ToolTip.visible: rowHover.hovered
                    ToolTip.text: "Click to mount " + root.label
                    onClicked: root.mediaController.mountStick(root.devicePath)
                }

                RowLayout {
                    id: rowContent
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.rowSpacing

                    UsbStickIcon {
                        id: stickIcon
                        objectName: "stickIcon"
                        size: Theme.iconSizeNormal
                        Layout.alignment: Qt.AlignVCenter
                        isSdCard: root.isSdCard
                        isFolder: root.isFolder
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        RowLayout {
                            Layout.fillWidth: true
                            Subtitle {
                                id: stickNameLabel
                                objectName: "stickLabel"
                                text: root.label
                                color: Theme.text
                            }
                            Item { Layout.fillWidth: true }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.tightSpacing
                            Label {
                                textFormat: Text.PlainText
                                objectName: "stickPathLabel"
                                text: root.mounted ? root.mountPoint : root.devicePath
                                color: Theme.textMuted
                                font.pointSize: Theme.baseFontPointSize * 0.9
                                elide: Text.ElideMiddle
                                // A Text's Layout.minimumWidth defaults to
                                // its implicit width, so without this the
                                // elide could never fire and a long mount
                                // point pushed the size beside it off the
                                // row. The maximum keeps a short path from
                                // stretching; the minimum lets a long one
                                // shorten.
                                Layout.minimumWidth: 0
                                // Whole pixels, with one to spare: a layout
                                // hands out whole pixels, and a Text given a
                                // fraction less than its natural width
                                // elides (/media/sebas/WHALESHARK2 measures
                                // 208.03 and got 208). Same fix as
                                // BackBreadcrumb's crumbs.
                                Layout.preferredWidth: Math.ceil(implicitWidth) + 1
                                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                                Layout.fillWidth: true
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "stickCapacityLabel"
                                visible: root.capacityBytes > 0
                                text: Theme.humanBytes(root.capacityBytes)
                                color: Theme.textMuted
                                font.pointSize: Theme.baseFontPointSize * 0.9
                            }
                            // How much of the stick is free: a short grey
                            // line, the free share of it green. The figure
                            // is in the tooltip. Gone while unknown.
                            Rectangle {
                                id: freeLine
                                objectName: "stickFreeLine"
                                readonly property string freeText: qsTr("%1 free").arg(Theme.humanBytes(root.freeBytes))
                                visible: root.mounted && root.totalBytes > 0
                                Layout.alignment: Qt.AlignVCenter
                                Layout.leftMargin: Theme.tightSpacing
                                Layout.preferredWidth: Math.round(Theme.scaled(72))
                                Layout.preferredHeight: 3
                                radius: 1.5
                                color: Theme.border
                                Rectangle {
                                    objectName: "stickFreeFill"
                                    height: parent.height
                                    radius: parent.radius
                                    color: Theme.good
                                    width: root.totalBytes > 0
                                        ? Math.round(parent.width * Math.min(1, root.freeBytes / root.totalBytes)) : 0
                                }
                                // Taller than the line, so it can be hit.
                                MouseArea {
                                    id: freeLineHover
                                    anchors.centerIn: parent
                                    width: parent.width
                                    height: Math.round(Theme.scaled(16))
                                    hoverEnabled: true
                                    acceptedButtons: Qt.NoButton
                                }
                                ToolTip.visible: freeLineHover.containsMouse
                                ToolTip.delay: 400
                                ToolTip.text: freeLine.freeText
                            }
                            Item { Layout.fillWidth: true }
                        }
                        // What is on the stick or, once it is unmounted,
                        // whether it may be pulled. One row for both, at
                        // one height, so pressing eject changes what the
                        // row says without moving it under the pointer.
                        RowLayout {
                            id: stickStateRow
                            objectName: "stickStateRow"
                            spacing: Theme.tightSpacing
                            Layout.preferredHeight: Math.max(unmountedLabel.implicitHeight,
                                                             deviceLibraryBadge.implicitHeight)
                            // "OK to unplug" where that is provably true,
                            // the old description where it is not: the
                            // reader asks this right after pressing eject.
                            StatusBadge {
                                objectName: "stickJobBadge"
                                visible: root.stickJob.length > 0
                                label: root.stickJob === "backup" ? "Backing up" : root.stickJob === "backup-archive" ? "Backup going here"
                                    : root.stickJob === "restore-source" ? "Restoring from it"
                                    : root.stickJob === "clone" ? "Copying onto it" : "Restoring"
                                badgeColor: Theme.accent
                                iconName: root.stickJob.startsWith("backup") ? "backup"
                                    : root.stickJob === "clone" ? "edit-copy" : "document-revert"
                            }
                            StatusBadge {
                                objectName: "okToUnplugBadge"
                                visible: !root.mounted && root.safeToUnplug
                                label: "OK to unplug"
                                badgeColor: Theme.good
                            }
                            Label {
                                textFormat: Text.PlainText
                                id: unmountedLabel
                                objectName: "unmountedLabel"
                                visible: !root.mounted && !root.safeToUnplug
                                text: "(not mounted)"
                                color: Theme.textMuted
                            }
                            // Said, not left as an empty line, for a
                            // mounted stick with no catalog on it.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "noLibraryLabel"
                                visible: root.mounted && !root.hasRekordbox
                                         && !root.hasEngine && !root.hasOneLibrary
                                text: root.unanswered ? "Doesn't answer" : "No library"
                                color: Theme.textMuted
                            }
                            StatusBadge {
                                id: deviceLibraryBadge
                                objectName: "deviceLibraryBadge"
                                visible: root.mounted && root.hasRekordbox
                                label: "DeviceLibrary"
                                badgeColor: Theme.accent
                            }
                            StatusBadge {
                                objectName: "oneLibraryBadge"
                                visible: root.mounted && root.hasOneLibrary
                                label: "OneLibrary"
                                badgeColor: Theme.accent
                            }
                            StatusBadge {
                                objectName: "engineBadge"
                                visible: root.mounted && root.hasEngine
                                label: FormatLabels.label("engine")
                                badgeColor: Theme.accent
                            }
                            StatusBadge {
                                objectName: "syncNeededBadge"
                                visible: root.mounted && (root.engineUpdate !== "" || root.syncNeeded)
                                label: root.libraryNeedsSync ? qsTr("%1 needs syncing").arg(FormatLabels.label("engine"))
                                    : "Sync Needed"
                                badgeColor: Theme.warnIcon
                                clickable: true
                                tooltipText: root.libraryNeedsSync
                                    ? qsTr("%1 changed tracks, playlists or ratings since Seabass last recorded "
                                      + "this stick, and %2 has not caught up. Click to open Sync after "
                                      + "%1 Export, which brings %2 in line.")
                                        .arg(FormatLabels.rekordbox).arg(FormatLabels.label("engine"))
                                    : qsTr("%1 exported since %2 last caught up, so cue points may differ "
                                      + "and the player may offer an import that replaces the "
                                      + "%2 side. Click "
                                      + "to open Sync Cue Points, where a save settles it.")
                                        .arg(FormatLabels.rekordbox).arg(FormatLabels.label("engine"))
                                onClicked: {
                                    const rekordboxPath = root.hasRow ? String(root.row.rekordboxPath || "") : "";
                                    const enginePath = root.hasRow ? String(root.row.enginePath || "") : "";
                                    if (root.libraryNeedsSync) {
                                        root.rekordboxExportSyncRequested(root.label, rekordboxPath, enginePath);
                                    } else {
                                        root.syncRequested(root.label, rekordboxPath, enginePath);
                                    }
                                }
                            }
                            StatusBadge {
                                objectName: "troubleBadge"
                                visible: root.trouble.length > 0
                                label: root.trouble === "worn" ? "Don't use for gigs"
                                    : root.trouble === "switch" ? "Write-protected" : "Cannot be written to"
                                badgeColor: root.trouble === "worn" ? Theme.danger : Theme.warnIcon
                                iconName: "dialog-warning"
                                clickable: root.trouble !== "switch"
                                tooltipText: root.troubleTooltip
                                onClicked: root.libraryHealthRequested(
                                    root.label, root.hasRow ? String(root.row.rekordboxPath || "") : "",
                                    root.hasRow ? String(root.row.enginePath || "") : "")
                            }
                            StatusBadge {
                                objectName: "speedAdviceBadge"
                                visible: root.mounted && root.speedAdviceLabel.length > 0
                                label: root.speedAdviceLabel
                                badgeColor: Theme.warnIcon
                                iconName: "dialog-warning"
                                clickable: true
                                tooltipText: root.speedAdviceTooltip
                                onClicked: root.stickPerformanceRequested(
                                    root.label, root.hasRow ? String(root.row.rekordboxPath || "") : "",
                                    root.hasRow ? String(root.row.enginePath || "") : "", root.mountPoint)
                            }
                            StatusBadge {
                                objectName: "slowWriteBadge"
                                visible: root.mounted && root.slowWrite !== null
                                label: "Writes slowly"
                                badgeColor: Theme.warnIcon
                                iconName: "dialog-warning"
                                clickable: true
                                tooltipText: root.slowWriteTooltip
                                onClicked: root.stickPerformanceRequested(
                                    root.label, root.hasRow ? String(root.row.rekordboxPath || "") : "",
                                    root.hasRow ? String(root.row.enginePath || "") : "", root.mountPoint)
                            }
                        }
                    }
                }
            }

            // An eject that runs long says why, next to the spinner. The
            // stick's name and its badges come first: in a narrow window
            // this text shortens into what they leave over, and is gone
            // when they leave nothing.
            Label {
                textFormat: Text.PlainText
                id: slowEjectLabel
                objectName: "slowEjectLabel"
                // What the name and the badges need, from implicit sizes
                // only, so the layout is not asked about itself.
                readonly property real roomLeft: contentColumn.width - stickIcon.width
                    - Math.max(stickNameLabel.implicitWidth, stickStateRow.implicitWidth)
                    - Theme.iconSizeLarge - 3 * Theme.rowSpacing
                visible: root.ejecting && root.ejectIsSlow
                text: root.isSdCard ? "Still writing data to the card\u2026"
                                    : "Still writing data to the USB stick\u2026"
                color: Theme.textMuted
                font.pointSize: Theme.baseFontPointSize * 0.9
                elide: Text.ElideRight
                // Same shape as stickPathLabel: a Text's minimum width is
                // its implicit width unless told otherwise, and whole
                // pixels with one to spare keep a text with room whole.
                Layout.minimumWidth: 0
                Layout.preferredWidth: Math.ceil(implicitWidth) + 1
                Layout.maximumWidth: Math.max(0, Math.min(Math.ceil(implicitWidth) + 1, Math.floor(roomLeft)))
                Layout.alignment: Qt.AlignVCenter
            }
            // Mount and unmount run on a background thread and can take
            // a moment: while this row's own operation is in flight, a
            // spinner stands in the eject button's place.
            SeabassBusyIndicator {
                objectName: "stickBusyIndicator"
                visible: root.thisRowBusy
                running: visible
                Layout.preferredWidth: Theme.iconSizeLarge
                Layout.preferredHeight: Theme.iconSizeLarge
                Layout.alignment: Qt.AlignVCenter
            }

            // A folder was never mounted, so there is nothing to eject:
            // the equivalent is dropping it from the list, which touches
            // nothing on disk.
            IconToolButton {
                visible: root.isFolder
                objectName: "closeFolderButton"
                // The text is what an assistive reader announces.
                text: "Remove from list"
                iconName: "window-close"
                iconSize: root.buttonIconSize
                Layout.preferredWidth: Theme.iconSizeLarge
                Layout.preferredHeight: Theme.iconSizeLarge
                Layout.alignment: Qt.AlignVCenter
                ToolTip.visible: hovered
                ToolTip.text: "Remove " + root.label + " from this list (nothing on disk is changed)"
                onClicked: root.closeFolderRequested(root.mountPoint)
            }

            IconToolButton {
                // Not gated on the app-wide busy flag: that disabled every
                // other row's button while any one stick's task ran, which
                // read as "eject does nothing". A click queues instead.
                visible: !root.thisRowBusy && !root.isFolder
                objectName: "ejectButton"
                // Not disabled while a job has the stick: the reason shows
                // on hover, and a click ejects nothing.
                enabled: true
                // Off while a job has the stick: the look of a disabled
                // ActionCard (its content at 0.4, its icon darkened).
                opacity: root.ejectWaits ? 0.4 : 1
                iconColor: root.ejectWaits ? Qt.darker(Theme.textMuted, 1.6) : Theme.text
                Accessible.description: root.mounted ? root.ejectRefusal : ""
                text: root.mounted ? "Eject" : "Mount"
                iconName: "media-eject"
                iconSize: root.buttonIconSize
                // Kept upright always: an eject icon turned over to mean
                // "mount" reads as a broken icon. The tooltip and the
                // click-anywhere row carry the "mount" meaning instead.
                Layout.preferredWidth: Theme.iconSizeLarge
                Layout.preferredHeight: Theme.iconSizeLarge
                Layout.alignment: Qt.AlignVCenter
                ToolTip.visible: hovered
                ToolTip.text: root.ejectToolTip
                onClicked: {
                    if (root.mounted && root.ejectRefusal.length > 0) {
                        return;
                    }
                    if (root.mounted) {
                        // Stop first: unmounting out from under an open
                        // file handle on the playing track would be bad.
                        root.playbackController.stop();
                        root.mediaController.unmountStick(root.devicePath);
                    } else {
                        root.mediaController.mountStick(root.devicePath);
                    }
                }
            }
        }

        // No wall of disabled cards for a stick that is not mounted yet
        // (click the row to mount it) or that has no library on it: this
        // line says what there is to do instead.
        Label {
            textFormat: Text.PlainText
            objectName: "noKnownLibraryLabel"
            Layout.fillWidth: true
            Layout.topMargin: Theme.tightSpacing
            visible: !root.hasKnownLibrary
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: root.unanswered
                ? "This stick doesn't answer yet, so Seabass can't tell what is on it. It is shown as soon as it answers. "
                  + "If that takes long and nothing is being copied to it, unplug it and plug it back in."
                : root.mounted
                ? qsTr("No DeviceLibrary or %1 detected on this stick. ").arg(FormatLabels.engineDjLibrary)
                  + (root.cloneSource !== null && root.cloneSource !== undefined
                     ? root.cloneSource.detail + " "
                     : "")
                  + (root.adviceState === "restore" && root.advice
                     ? root.advice.detail + " (" + root.advice.backupLabel + ")"
                     : "Restore a backup onto it, or format it.")
                : "Click to mount, then Seabass will show what's available here."
        }
    }
}
