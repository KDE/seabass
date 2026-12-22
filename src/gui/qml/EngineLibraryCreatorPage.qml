// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Creates a brand-new Engine Library from this stick's existing rekordbox
// export -- for a stick (or SD card) that only has a rekordbox Device
// Library and no Engine Library at all, so Denon Engine OS hardware
// (e.g. Prime GO+) has something native to browse. The first feature in
// this app that fabricates an entire new database from scratch rather
// than modifying an existing, already-recognized one; out of the
// experimental setting since 2026-11-19, see docs/experimental-features.md.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    // Only used to re-detect once the library exists; see onWriteFinished.
    required property var mediaController

    EngineLibraryCreatorController {
        id: controller
    }
    // The stick the page shows is the one create() may write (#383).
    Component.onCompleted: controller.readStick(root.rekordboxPath)
    // Exposed so a test can raise the controller's own signals against
    // the page. The page owns its controller rather than being handed
    // one, so without this there is no way to check what it does when a
    // write finishes short of writing a real Engine library to a stick.
    readonly property alias controller: controller

    // 0=V1, 1=V2, 2=V3 -- see infrastructure::engine::EngineSchemaGeneration.
    // 3.x is the default: it is what current Engine OS firmware and Engine
    // DJ 3.0 and later write. Create Engine Library writes schema 3.0.2,
    // what Engine DJ 4.5 to 5.3 write and the one a Prime 4 took from it
    // on 2026-11-08; Engine DJ 5.4 writes 3.0.3 and updates a 3.0.2
    // library itself. 2.x is for a unit not updated since 2023;
    // 1.x for the MCX8000, which never left Engine Prime 1.6.1, and units
    // never updated past it. Still a real choice, so a mismatch can be
    // fixed by trying another generation, not a new build.
    property int schemaGeneration: 2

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
                middleLabel: root.stickLabel
                title: "Create Engine Library"
                backEnabled: !controller.busy
                backDisabledTooltip: "Wait for creation to finish before leaving this page"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator { running: controller.busy; visible: controller.busy; implicitWidth: 20; implicitHeight: 20 }
        }
    }

    MessageDialog {
        id: confirmDialog
        severity: SeabassDialog.Warning
        title: "Create Engine Library?"
        headline: "This creates a brand new \"Engine Library\" folder on this stick from the current "
            + "DeviceLibrary export."
        detailText: "It does not touch DeviceLibrary's own data at all. The player analyses every "
            + "track that comes without rekordbox's beat grid and waveform the first time it loads it."
        acceptText: "Create"
        onAccepted: controller.create(root.rekordboxPath, root.schemaGeneration, root.stickLabel)
    }

    // Write mode: the lock refusal and the summary. OK on the summary
    // goes back after a cancelled run (nothing was created) and stays
    // after a completed one.
    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: {
            EditSessionRegistry.removeLock(controller.libraryId);
            controller.create(root.rekordboxPath, root.schemaGeneration, root.stickLabel);
        }
    }
    OperationSummaryDialog {
        id: summaryDialog
        objectName: "summaryDialog"
        onAccepted: {
            if (summaryDialog.cancelled) {
                root.StackView.view.pop();
            }
        }
    }
    Connections {
        target: controller
        function onLockRefused(holder) { lockedDialog.openFor(controller.libraryId, holder); }
        // A run starts (the user's, or the one that runs again once a
        // pulled stick is back, #232): the last run's summary is stale.
        function onBusyChanged() {
            if (controller.busy) {
                summaryDialog.close();
            }
        }
        function onWriteFinished(summary) {
            // What a stick HAS is a snapshot taken by detect(), and the
            // only thing that re-takes it by itself is a udev hotplug
            // event. This wrote an Engine library into a folder on a
            // stick that is already mounted, so nothing fires, and the
            // stick list goes on saying there is no Engine library:
            // Browse offers no Engine side, and Create is still on offer
            // for a library that now exists.
            //
            // Here rather than on the stick list's activation, so the
            // rescan happens once, after a library was actually created,
            // instead of on every return to the list -- detect() is a
            // synchronous scan of every mounted stick and ends in a full
            // model reset, which would throw away scroll position and
            // every row's state each time.
            // Anything but a clean cancel. A cancel is the one outcome
            // that cannot have put a file on the stick: the library is
            // built in a scratch directory and only copied across at the
            // end, and cancelling discards the scratch copy.
            //
            // A FAILURE is not the same thing, and skipping it here was a
            // bug. The copy onto the stick is one recursive copy inside
            // the same try, so a full stick or an I/O error part way
            // leaves a partial Engine Library folder behind and still
            // reports an error. Without a re-detect the list goes on
            // offering "Create Engine Library", and the retry is refused
            // by the creator's own "already exists" check with no way out
            // short of replugging the stick.
            if (!summary.cancelled) {
                root.mediaController.detect();
            }
            summaryDialog.show(summary);
        }
    }

    PageScrollView {
        anchors.fill: parent
        anchors.margins: 16

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            PageSection {
                title: "What's included"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    Label {
                        objectName: "includedText"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: "Title, artist, BPM, key, duration, bitrate, rating, comment, cover art, hot "
                            + "cues and hot loops, and your playlists and folders in their order. The first "
                            + "memory cue of a track becomes its cue point."
                    }
                    Label {
                        objectName: "includedNote"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "The player analyses every track that comes without rekordbox's beat grid and "
                            + "waveform the first time it loads it. Streaming tracks and tracks without a "
                            + "file path are left out."
                    }
                }
            }

            PageSection {
                title: "Engine schema generation"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    ButtonGroup { id: schemaGroup }
                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        text: qsTr("%1 1.x (MCX8000, units never updated)").arg(FormatLabels.engineDjOs)
                        ButtonGroup.group: schemaGroup
                        checked: root.schemaGeneration === 0
                        onToggled: if (checked) root.schemaGeneration = 0
                    }
                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        text: qsTr("%1 2.x (hardware not updated since 2023)").arg(FormatLabels.engineDjOs)
                        ButtonGroup.group: schemaGroup
                        checked: root.schemaGeneration === 1
                        onToggled: if (checked) root.schemaGeneration = 1
                    }
                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        text: qsTr("%1 3.x and newer (all current hardware, %2 3.0 and later)").arg(FormatLabels.engineDjOs).arg(FormatLabels.engineDj)
                        ButtonGroup.group: schemaGroup
                        checked: root.schemaGeneration === 2
                        onToggled: if (checked) root.schemaGeneration = 2
                    }
                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "Not sure which your unit needs? Any Denon unit updated since 2023 takes 3.x. "
                            + "If the unit doesn't recognize the result, delete the \"Engine Library\" folder "
                            + "and try a different generation."
                    }
                }
            }

            RowLayout {
                spacing: 12
                Button {
                    text: "Create Engine Library"
                    enabled: !controller.busy
                    onClicked: confirmDialog.open()
                }
            }

            Label {
                visible: controller.errorMessage.length > 0
                text: controller.errorMessage
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                visible: controller.statusMessage.length > 0
                text: controller.statusMessage
                color: Theme.good
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            // #232: the stick came back after a pull during the copy, and is
            // checked. Carry On lists what the stopped copy left; only the
            // OK removes it, and then the library is created again.
            RowLayout {
                objectName: "carryOnRow"
                Layout.fillWidth: true
                visible: controller.canCarryOn === true && controller.carryOnRemoves.length === 0
                spacing: 8
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: "The USB Stick is back and checked. Carry On shows what the stopped copy left on it; "
                        + "nothing is removed until you say OK."
                }
                Button {
                    objectName: "carryOnButton"
                    text: "Carry On"
                    onClicked: controller.carryOn()
                }
            }
            ColumnLayout {
                objectName: "carryOnPreview"
                Layout.fillWidth: true
                visible: controller.canCarryOn === true && controller.carryOnRemoves.length > 0
                spacing: 8
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: "The stopped copy left these on the USB Stick. OK removes them, and only them, then "
                        + "creates the library again:"
                }
                Repeater {
                    model: controller.carryOnRemoves
                    delegate: Label {
                        required property string modelData
                        Layout.fillWidth: true
                        elide: Text.ElideMiddle
                        text: modelData
                    }
                }
                RowLayout {
                    spacing: 12
                    Button {
                        objectName: "carryOnOkButton"
                        text: "OK"
                        onClicked: controller.confirmCarryOn()
                    }
                    Button {
                        objectName: "carryOnNotNowButton"
                        text: "Not Now"
                        onClicked: controller.keepCarryOnForLater()
                    }
                }
            }
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: controller.busy
        current: controller.scanCurrent
        total: controller.scanTotal
        label: (controller.currentPhase.length > 0 ? controller.currentPhase + "..." : "Working...")
            + (controller.currentPhase === "Copying to stick" ? " Do not remove your USB stick." : "")
        cancellable: controller.cancellable
        note: root.speedNote(controller.currentPhase, controller.writeSpeed)
        onCancelRequested: controller.cancelWrite()
    }

    // The copy to the stick's speed, once the stick has taken some of it
    // (the controller's writeSpeed is measured after a flush); nothing in
    // any other phase or where it could not be measured.
    function speedNote(phase, bytesPerSecond) {
        if (phase !== "Copying to stick" || !(bytesPerSecond > 0)) {
            return "";
        }
        return "Writing to the stick at " + (bytesPerSecond / (1024 * 1024)).toFixed(1) + " MiB/s";
    }
}
