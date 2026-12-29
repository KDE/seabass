// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's page for analysis files that are not in the folder a
// track's path gives (#551). The ticked tracks are one staged change.
HealthCheckPage {
    id: root

    checkTitle: "Analysis in the wrong folder"

    readonly property string error: consistencyController?.analysisFolderError ?? ""
    readonly property var tracks: consistencyController?.analysisFolders ?? []
    readonly property int tickedCount: consistencyController?.analysisFolderTickedCount ?? 0
    readonly property int stagedCount: consistencyController?.analysisFolderStagedCount ?? 0
    readonly property bool canStage: !consistencyController?.busy && !consistencyController?.writing
        && !consistencyController?.stickReadOnly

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
            : "Players look for a song's analysis in a folder its path gives, and these songs have it elsewhere, "
              + "so they play without waveform and beat grid. Moving the files fixes that, and the old files go "
              + "once nothing names them."
    }

    // The default ticks are only ticks until something stages them.
    Button {
        objectName: "stageTickedButton"
        visible: root.tickedCount > root.stagedCount
        text: "Stage Ticked"
        enabled: root.canStage
        onClicked: consistencyController?.stageTickedAnalysisFolders()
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
                        enabled: root.canStage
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
                    }
                }
            }
        }
    }
}
