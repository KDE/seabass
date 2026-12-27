// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/OtherSticks.js" as OtherSticks

// Update Backup Stick (#348): what this stick has otherwise than the one it
// is backed up on. It reads both and changes neither: there is no Save yet.
Page {
    id: root
    // The main stick.
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    // The window's MediaController, whose sticks can be chosen as the backup.
    property var mediaController: null

    // Overridable so a test can hand in a fake; the app never sets it.
    property var controller: realController
    BackupUpdateController {
        id: realController
    }

    readonly property string mainName: root.stickLabel.length > 0 ? root.stickLabel : "this stick"

    // The other sticks with a library, and the one chosen, by its key.
    property var others: []
    property string chosenKey: ""
    readonly property var chosen: root.others.find((other) => other.key === root.chosenKey) ?? null
    // The one compared with last: what is shown is about it.
    property string comparedName: ""

    function readOthers() {
        root.others = OtherSticks.list(root.mediaController?.sticks ?? null, root.rekordboxPath, root.enginePath,
                                       root.stickLabel)
            .filter(({stick, other}) => (stick.mounted || stick.isFolder)
                && other.rekordboxPath.length + other.enginePath.length > 0)
            .map(({other}) => other);
    }
    function compareWith(key) {
        root.chosenKey = key;
        if (root.chosen === null) {
            return;
        }
        root.comparedName = root.chosen.name;
        root.controller.compare(root.rekordboxPath, root.enginePath, root.chosen.rekordboxPath, root.chosen.enginePath);
    }

    Component.onCompleted: {
        root.readOthers();
        // Nothing to choose: go ahead.
        if (root.others.length === 1) {
            root.compareWith(root.others[0].key);
        }
    }
    Connections {
        target: root.mediaController?.sticks ?? null
        ignoreUnknownSignals: true
        function onModelReset() { root.readOthers(); }
        function onRowsInserted() { root.readOthers(); }
        function onRowsRemoved() { root.readOthers(); }
        function onDataChanged() { root.readOthers(); }
    }

    // What a group is, and what an update would do with it.
    function groupTitle(group) {
        switch (group) {
        case "ask": return "For you to decide";
        case "newTracks": return "New tracks";
        case "playlists": return "Playlists";
        case "cues": return "Cue points";
        case "analysis": return "Beat grids and waveforms";
        case "details": return "Ratings, comments and genres";
        case "removed": return "No longer on " + root.mainName;
        case "backupsOwn": return "Only on " + root.comparedName;
        default: return "Not compared";
        }
    }
    function groupText(group) {
        switch (group) {
        case "ask": return "The two differ, and Seabass cannot tell which of them is newer. An update would ask you.";
        case "newTracks": return "An update would copy them to " + root.comparedName + ".";
        case "playlists":
        case "cues":
        case "analysis":
        case "details":
            // Without a note only what the backup stick lacks is here.
            return root.controller.hasNote
                ? "Changed on " + root.mainName + ". An update would bring " + root.comparedName + " in line."
                : "On " + root.mainName + " and missing on " + root.comparedName + ". An update would add it.";
        case "removed": return "They were on both sticks after the last update. An update would leave them on "
            + root.comparedName + " unless you tick them.";
        case "backupsOwn": return "Changed or added on " + root.comparedName + " itself. An update would leave them as they are.";
        default: return "Seabass cannot say how these stand, so an update would leave them alone.";
        }
    }

    header: ToolBar {
        // Every side zeroed: see ScanPage.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }
        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing
            BackBreadcrumb {
                stack: root.StackView.view
                middleLabel: root.stickLabel
                title: "Update Backup Stick"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            // The card that opens this page is behind the setting.
            ExperimentalBadge {
                Layout.alignment: Qt.AlignVCenter
            }
            Item { Layout.fillWidth: true }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        Label {
            objectName: "introText"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: "Shows how " + root.mainName + " differs from its backup stick: tracks, playlists, cue points, "
                + "beat grids, ratings and comments. This page only compares: nothing is written to either stick."
        }

        RowLayout {
            Layout.fillWidth: true
            visible: root.others.length > 0
            spacing: Theme.rowSpacing
            Label {
                text: "Backup stick"
            }
            ComboBox {
                id: stickChoice
                objectName: "stickChoice"
                Layout.preferredWidth: Theme.scaled(280)
                enabled: !root.controller.busy
                model: root.others
                textRole: "name"
                valueRole: "key"
                displayText: root.chosen !== null ? root.chosen.name : "Choose a stick"
                currentIndex: root.others.findIndex((other) => other.key === root.chosenKey)
                onActivated: (index) => root.compareWith(root.others[index].key)
            }
            Button {
                objectName: "compareAgainButton"
                text: "Compare Again"
                visible: root.chosen !== null
                enabled: !root.controller.busy
                onClicked: root.compareWith(root.chosenKey)
            }
            Item { Layout.fillWidth: true }
        }

        Label {
            objectName: "compareError"
            Layout.fillWidth: true
            visible: text.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: Theme.danger
            text: root.controller.errorMessage
        }

        WarningBanner {
            objectName: "noteBanner"
            visible: root.controller.compared && root.controller.noteTrouble.length > 0
            text: root.controller.noteTrouble + " Without it Seabass cannot tell which stick a difference comes from."
        }
        Label {
            objectName: "noNoteText"
            Layout.fillWidth: true
            visible: root.controller.compared && !root.controller.hasNote && root.controller.noteTrouble.length === 0
                && !root.controller.nothingToDo
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: Theme.textMuted
            text: "Seabass has not updated " + root.comparedName + " from " + root.mainName + " before, so it cannot tell "
                + "which of the two a difference comes from. After a first update it can."
        }

        Label {
            // All that could be compared is alike, and the list names what
            // could not.
            objectName: "alikeText"
            Layout.fillWidth: true
            visible: root.controller.compared && root.controller.nothingToDo && list.count > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: "No difference in what could be compared."
        }

        ListView {
            id: list
            objectName: "differenceList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: root.controller.rows
            spacing: 0
            reuseItems: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: BigScrollBar {}
            readonly property real foldIconSize: Theme.scaled(16)

            EmptyState {
                objectName: "noOtherStick"
                visible: root.others.length === 0 && !root.controller.busy && !root.controller.compared
                text: "No other stick to compare with"
                detail: "Plug in the backup stick as well. It appears here once it is mounted and has a library."
            }
            EmptyState {
                objectName: "nothingToDo"
                visible: root.controller.compared && root.controller.nothingToDo && list.count === 0
                tone: "good"
                text: root.comparedName + " is up to date"
                detail: "Everything on " + root.mainName + " is on it, and the same."
            }

            delegate: Item {
                id: line
                required property int index
                required property string kind
                required property string group
                // Undefined where the line has none.
                required property var count
                required property var folded
                required property var title
                required property var artist
                required property var lines
                required property var libraries
                required property var declinedBefore
                readonly property bool isHeader: line.kind === "header"

                width: list.width - (list.ScrollBar.vertical.visible ? list.ScrollBar.vertical.width : 0)
                height: (line.isHeader ? headerColumn.implicitHeight : rowColumn.implicitHeight) + 2 * Theme.tightSpacing

                AbstractButton {
                    id: headerButton
                    objectName: "groupHeader_" + line.group
                    anchors.fill: parent
                    visible: line.isHeader
                    padding: 0
                    text: root.groupTitle(line.group)
                    onClicked: root.controller.toggleFold(line.index)
                    background: Rectangle {
                        color: headerButton.hovered || headerButton.visualFocus ? Theme.surface : "transparent"
                        radius: Theme.cornerRadius
                    }
                    contentItem: Item {
                        ColumnLayout {
                            id: headerColumn
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 0
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Theme.tightSpacing
                                SeabassIcon {
                                    iconName: line.folded === true ? "arrow-right" : "arrow-down"
                                    size: list.foldIconSize
                                }
                                Subtitle {
                                    Layout.fillWidth: true
                                    text: root.groupTitle(line.group) + " (" + (line.count ?? 0) + ")"
                                    elide: Text.ElideRight
                                }
                            }
                            Label {
                                Layout.fillWidth: true
                                Layout.leftMargin: list.foldIconSize + Theme.tightSpacing
                                wrapMode: Text.WordWrap
                                textFormat: Text.PlainText
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                text: root.groupText(line.group)
                            }
                        }
                    }
                }

                ColumnLayout {
                    id: rowColumn
                    objectName: "differenceRow"
                    visible: !line.isHeader
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: list.foldIconSize + Theme.tightSpacing
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 0
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Theme.rowSpacing
                        Label {
                            objectName: "rowTitle"
                            Layout.fillWidth: true
                            text: ((line.artist ?? "").length > 0 ? line.artist + ": " : "") + (line.title ?? "")
                            textFormat: Text.PlainText
                            wrapMode: line.kind === "note" ? Text.WordWrap : Text.NoWrap
                            elide: line.kind === "note" ? Text.ElideNone : Text.ElideRight
                        }
                        Label {
                            objectName: "rowLibraries"
                            visible: text.length > 0
                            text: (line.libraries ?? []).map((format) => FormatLabels.label(format)).join(", ")
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                    }
                    Label {
                        objectName: "rowLines"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: (line.lines ?? []).join("\n")
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                    }
                    Label {
                        objectName: "rowDeclined"
                        Layout.fillWidth: true
                        visible: line.declinedBefore === true
                        text: "Left out at the last update, so it would not be ticked."
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                    }
                }
            }
        }
    }

    BusyOverlay {
        objectName: "compareBusyOverlay"
        anchors.fill: parent
        busy: root.controller.busy
        current: root.controller.scanCurrent
        total: root.controller.scanTotal
        label: "Comparing " + root.mainName + " with " + root.comparedName + "..."
        currentItem: root.controller.scanLabel
        cancellable: true
        onCancelRequested: root.controller.cancel()
    }
}
