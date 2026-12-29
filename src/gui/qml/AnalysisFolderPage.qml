// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's page for analysis files that are not in the folder a
// track's path gives (#551). The ticked tracks are one staged change: a
// tick is the staging, and nothing is ticked when the page opens.
HealthCheckPage {
    id: root

    checkTitle: "Analysis in the wrong folder"

    readonly property string error: consistencyController?.analysisFolderError ?? ""
    readonly property var tracks: consistencyController?.analysisFolders ?? []
    readonly property bool looked: consistencyController?.analysisFoldersLooked ?? false
    readonly property int seabassMadeCount: consistencyController?.analysisFolderSeabassMadeCount ?? 0
    readonly property bool seabassMadeStaged: consistencyController?.analysisFolderSeabassMadeStaged ?? false
    readonly property bool canStage: !consistencyController?.busy && !consistencyController?.writing
        && !consistencyController?.stickReadOnly

    Component.onCompleted: consistencyController?.lookAtAnalysisFolders()
    Component.onDestruction: consistencyController?.stopLookingAtAnalysisFolders()

    // What a row says of where its files go, once the folders were looked at.
    function placeText(row) {
        switch (row.place) {
        case "":
            return "Looking at the folder its path gives…";
        case "player":
            return "A player's own file for this song is there: its cue points (" + row.theirCues
                + ") go into the moved analysis.";
        case "same":
            return "The same analysis is there already, with no row naming it: it is replaced, and backed up.";
        case "conflict":
            return "Another analysis of this song is already there, and it differs from the one the library names: "
                + row.differs + ". Ticked, the one the library names "
                + "goes there and the other one goes: it is backed up and named in the save's summary, "
                + "and Undo Last Save brings it back.";
        case "kept":
        case "cannottell":
        case "nofolder":
        case "nothing":
        case "another":
            return "Left as it is: " + row.why;
        default:
            return "";
        }
    }

    function canMove(row) {
        return row.place === "free" || row.place === "player" || row.place === "same" || row.place === "conflict";
    }

    function fileName(path) {
        const parts = path.split("/").filter(p => p.length > 0);
        return parts.length > 0 ? parts[parts.length - 1] : path;
    }

    Label {
        textFormat: Text.PlainText
        objectName: "analysisFolderSummary"
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        text: root.error.length > 0 ? "The check could not run: " + root.error
            : root.tracks.length === 0 ? "Every song's analysis is in the folder its path gives."
            : "Players look for a song's analysis in the folder its path gives, and the library names files "
              + "elsewhere for these songs. Moving the files puts them where players look, and the old files go "
              + "once nothing names them."
    }

    // One tick for the common case: every row Seabass made that moves with
    // no choice to make. Never rekordbox's rows, never a conflict.
    SeabassCheckBox {
        objectName: "allSeabassMade"
        visible: root.tracks.length > 0
        enabled: root.canStage && root.looked && root.seabassMadeCount > 0
        checked: root.seabassMadeStaged
        text: root.looked ? "All that Seabass made (" + root.seabassMadeCount + ")" : "All that Seabass made"
        onToggled: consistencyController?.setAllSeabassMadeAnalysisFolders(checked)
    }

    Flickable {
        id: rowsView
        objectName: "analysisFolderView"
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        contentWidth: width
        contentHeight: rowsColumn.implicitHeight
        bottomMargin: root.saveClearance
        interactive: contentHeight + bottomMargin > height
        ScrollBar.vertical: BigScrollBar {}
        ColumnLayout {
            id: rowsColumn
            width: rowsView.width
            spacing: Theme.sectionSpacing
            Repeater {
                model: root.tracks
                delegate: RowLayout {
                    id: trackRow
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing
                    SeabassCheckBox {
                        objectName: "pick_" + trackRow.modelData.key
                        enabled: root.canStage && (trackRow.modelData.ticked || root.canMove(trackRow.modelData))
                        checked: trackRow.modelData.ticked
                        onToggled: consistencyController?.setAnalysisFolderTicked(trackRow.modelData.key, checked)
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0
                        Label {
                            textFormat: Text.PlainText
                            objectName: "title_" + trackRow.modelData.key
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                            font.bold: true
                            text: trackRow.modelData.title.length > 0 ? trackRow.modelData.title
                                : root.fileName(trackRow.modelData.path)
                        }
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            elide: Text.ElideMiddle
                            color: Theme.textMuted
                            text: (trackRow.modelData.artist.length > 0 ? trackRow.modelData.artist + " · " : "")
                                + trackRow.modelData.path
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "folder_" + trackRow.modelData.key
                            Layout.fillWidth: true
                            elide: Text.ElideMiddle
                            color: Theme.textMuted
                            text: "Analysis now in " + trackRow.modelData.folder
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rekordbox_" + trackRow.modelData.key
                            visible: trackRow.modelData.rekordboxOwn
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: "rekordbox put it there"
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "place_" + trackRow.modelData.key
                            visible: text.length > 0
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: trackRow.modelData.place === "conflict" ? Theme.warnText : Theme.textMuted
                            text: root.placeText(trackRow.modelData)
                        }
                    }
                }
            }
        }
    }
}
