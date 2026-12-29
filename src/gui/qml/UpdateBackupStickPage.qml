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
    property var playbackController: null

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
    property var comparedPaths: ({rekordboxPath: "", enginePath: ""})
    readonly property real coverSide: Theme.iconSizeNormal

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
        root.comparedPaths = {rekordboxPath: root.chosen.rekordboxPath, enginePath: root.chosen.enginePath};
        // Both are read anew, by whichever button.
        EditSessionRegistry.pageReadsAgain(root);
        root.controller.compare(root.rekordboxPath, root.enginePath, root.chosen.rekordboxPath, root.chosen.enginePath);
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    // The backup is not in the list while it is out: the comparison says so.
    function readAgain() {
        if (root.chosen !== null) {
            root.compareWith(root.chosenKey);
        } else if (root.comparedName.length > 0) {
            root.controller.compare(root.rekordboxPath, root.enginePath, root.comparedPaths.rekordboxPath,
                                    root.comparedPaths.enginePath);
        }
    }
    readonly property var alsoReads: [root.comparedPaths.rekordboxPath, root.comparedPaths.enginePath]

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

    // The library folder a row's track is played from.
    function libraryPathOf(play) {
        const paths = play.onMain ? root : root.comparedPaths;
        return play.format === "engine" ? paths.enginePath : paths.rekordboxPath;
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
        case "toldOnly": return "Titles, artists, albums and keys";
        case "backupsOwn": return "Left as they are on " + root.comparedName;
        default: return "Not compared";
        }
    }
    // Of what is not compared the number is of tracks and playlists, not of
    // the reasons they are listed under.
    function countsText(counts) {
        const parts = [[counts.tracks, "track"], [counts.playlists, "playlist"], [counts.libraries, "library"]]
            .filter(([number]) => number > 0)
            .map(([number, what]) => number + " " + (number === 1 ? what : what === "library" ? "libraries" : what + "s"));
        return parts.join(", ") + (counts.more && parts.length > 0 ? " and more" : "");
    }
    function headerText(group, count, counts) {
        const number = counts ? root.countsText(counts) : String(count ?? 0);
        return root.groupTitle(group) + (number.length > 0 ? " (" + number + ")" : "");
    }
    readonly property string neverCompared: "Not compared: the order of the playlists, track colours, covers, years and "
        + "play counts."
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
                ? "Changed or added on " + root.mainName + ". An update would bring " + root.comparedName + " in line."
                : "On " + root.mainName + " and missing on " + root.comparedName + ". An update would add it.";
        case "removed": return "They were on both sticks after the last update. An update would leave them on "
            + root.comparedName + " unless you tick them.";
        case "toldOnly": return "They differ on the two sticks. An update cannot bring these in line yet.";
        case "backupsOwn":
            // Without a note nobody knows whether they were added here.
            return root.controller.hasNote
                ? "Changed, added or taken out on " + root.comparedName + " since the last update. An update would leave that as it is."
                : "On " + root.comparedName + " and not on " + root.mainName + ". An update would leave them as they are.";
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
                + "beat grids, ratings and comments. This page only compares: no track, playlist or library on either "
                + "stick is changed."
        }

        RowLayout {
            Layout.fillWidth: true
            visible: root.others.length > 0
            spacing: Theme.rowSpacing
            Label {
                textFormat: Text.PlainText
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
            text: "No difference in what could be compared. " + root.neverCompared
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
                text: "No difference found"
                detail: "The tracks and playlists on " + root.mainName + " and " + root.comparedName + " are the same, with "
                    + "their cue points, beat grids, waveforms, ratings, comments, genres, titles, artists, albums and "
                    + "keys. " + root.neverCompared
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
                required property var about
                required property var artwork
                required property var play
                required property var counts
                readonly property bool isHeader: line.kind === "header"
                readonly property bool isPlaylist: line.kind === "row" && line.about === "playlist"
                readonly property bool noteFolds: line.kind === "note" && line.folded !== undefined
                readonly property bool isTrack: line.kind === "row" && !line.isPlaylist

                width: list.width - (list.ScrollBar.vertical.visible ? list.ScrollBar.vertical.width : 0)
                height: (line.isHeader ? headerColumn.implicitHeight
                    : Math.max(rowColumn.implicitHeight, line.kind === "row" ? root.coverSide : 0)) + 2 * Theme.tightSpacing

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
                                    objectName: "groupTitle"
                                    text: root.headerText(line.group, line.count, line.counts)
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

                // A reason with many names: they show once it is opened.
                AbstractButton {
                    id: noteButton
                    objectName: "noteFold"
                    anchors.fill: parent
                    visible: line.noteFolds
                    padding: 0
                    text: (line.title ?? "") + " " + (line.counts ? root.countsText(line.counts) : "")
                    onClicked: root.controller.toggleFold(line.index)
                    background: Rectangle {
                        color: noteButton.hovered || noteButton.visualFocus ? Theme.surface : "transparent"
                        radius: Theme.cornerRadius
                    }
                    contentItem: Item {}
                }

                HoverHandler {
                    id: rowHover
                }
                PlayableCover {
                    id: rowCover
                    objectName: "rowCover"
                    visible: line.isTrack
                    x: list.foldIconSize + Theme.tightSpacing
                    // By the title, however many lines are under it.
                    y: Theme.tightSpacing
                    width: root.coverSide
                    height: root.coverSide
                    source: line.isTrack ? line.artwork ?? "" : ""
                    playbackController: root.playbackController
                    playSource: line.isTrack ? ({format: line.play.format, libraryPath: root.libraryPathOf(line.play),
                                                 sourceId: line.play.sourceId}) : ({})
                    playFilePath: line.isTrack ? line.play.filePath : ""
                    unavailableText: "No audio file on the stick for this track"
                    playText: "Play the track from " + (line.isTrack && line.play.onMain ? root.mainName : root.comparedName)
                    rowHovered: rowHover.hovered
                    onPlayRequested: root.playbackController.load(line.play.format, root.libraryPathOf(line.play),
                        line.play.sourceId, line.play.filePath, line.title, line.artist ?? "", line.artwork ?? "", line.play.cues)
                }
                PlaylistThumbnail {
                    objectName: "rowThumbnail"
                    visible: line.isPlaylist
                    x: rowCover.x
                    y: rowCover.y
                    width: root.coverSide
                    height: root.coverSide
                    source: line.isPlaylist ? line.artwork ?? "" : ""
                }

                ColumnLayout {
                    id: rowColumn
                    objectName: "differenceRow"
                    visible: !line.isHeader
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: list.foldIconSize + Theme.tightSpacing
                        + (line.kind === "row" ? root.coverSide + Theme.rowSpacing : 0)
                    anchors.rightMargin: Theme.rowSpacing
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
                            textFormat: Text.PlainText
                            objectName: "rowLibraries"
                            visible: text.length > 0
                            text: (line.libraries ?? []).map((format) => FormatLabels.label(format)).join(", ")
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                    }
                    RowLayout {
                        visible: line.noteFolds
                        spacing: Theme.tightSpacing
                        SeabassIcon {
                            iconName: line.folded === true ? "arrow-right" : "arrow-down"
                            size: list.foldIconSize
                        }
                        Label {
                            objectName: "noteCount"
                            text: line.noteFolds && line.counts ? root.countsText(line.counts) : ""
                            textFormat: Text.PlainText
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
                        textFormat: Text.PlainText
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
