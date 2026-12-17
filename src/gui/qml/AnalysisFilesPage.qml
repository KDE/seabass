// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's page for broken analysis files (#363): the tracks whose
// .DAT, .EXT or .2EX is damaged, cannot be read, or is missing. The check
// reads every one of them, so it is started and stopped here, by hand, and
// what it found when stopped stays listed. Writes nothing.
Page {
    id: root
    property string stickLabel: ""
    required property string rekordboxPath

    // The hub's, which keeps the list while this page is closed; null once
    // the hub is gone.
    property QtObject sharedController: null
    AnalysisFilesController {
        id: ownController
    }
    readonly property QtObject controller: root.sharedController !== null ? root.sharedController : ownController
    readonly property bool busy: root.controller?.busy ?? false
    readonly property bool checked: root.controller?.checked ?? false
    readonly property int brokenCount: root.controller?.brokenCount ?? 0
    readonly property var unreadLibraries: root.controller?.unreadLibraries ?? []

    function stateText(file) {
        if (file.state === "missing") {
            return file.name + " is missing";
        }
        return file.name + (file.state === "damaged" ? " is damaged" : " cannot be read");
    }

    header: ToolBar {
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
                stickLabel: root.stickLabel
                middleLabel: "Library Health"
                title: "Broken analysis files"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.rowSpacing

        Label {
            objectName: "analysisFilesIntro"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "A track's beat grid, waveforms and rekordbox cue points are in its analysis files. A pulled stick or "
                + "worn flash can leave one damaged, and a player then shows no grid or waveform for the track. "
                + "This check reads every one of them and changes nothing."
        }
        RowLayout {
            spacing: Theme.rowSpacing
            Button {
                objectName: "analysisFilesScanButton"
                text: root.busy ? "Stop" : root.checked ? "Check Again" : "Check All Tracks"
                enabled: root.rekordboxPath.length > 0
                onClicked: root.busy ? root.controller.stop() : root.controller.scan(root.rekordboxPath)
            }
            ProgressBar {
                objectName: "analysisFilesProgress"
                visible: root.busy
                Layout.preferredWidth: 240
                indeterminate: (root.controller?.scanTotal ?? 0) === 0
                to: Math.max(1, root.controller?.scanTotal ?? 1)
                value: root.controller?.scanCurrent ?? 0
            }
            Label {
                visible: root.busy && (root.controller?.scanTotal ?? 0) > 0
                color: Theme.textMuted
                text: (root.controller?.scanCurrent ?? 0) + " of " + (root.controller?.scanTotal ?? 0) + " tracks"
            }
        }
        Label {
            objectName: "analysisFilesError"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: root.controller?.errorMessage ?? ""
        }
        Label {
            objectName: "analysisFilesSummary"
            visible: root.checked && !root.busy
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: {
                const checkedCount = root.controller?.checkedCount ?? 0;
                const trackCount = root.controller?.trackCount ?? 0;
                const read = root.controller?.stopped
                    ? "Stopped after " + checkedCount + " of " + trackCount + " tracks. "
                    : trackCount === 1 ? "One track checked. " : trackCount + " tracks checked. ";
                const found = root.brokenCount === 0 ? "No broken analysis files found."
                    : root.brokenCount === 1 ? "One has a broken analysis file."
                                             : root.brokenCount + " have broken analysis files.";
                return read + found + (root.unreadLibraries.length > 0
                    ? " " + root.unreadLibraries.join(" and ") + " could not be read, so its tracks were not checked." : "");
            }
        }
        ListView {
            id: list
            objectName: "analysisFilesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: Theme.sectionSpacing
            model: root.controller?.broken ?? []
            ScrollBar.vertical: BigScrollBar {}
            delegate: ColumnLayout {
                id: trackRow
                required property var modelData
                required property int index
                width: ListView.view.width
                spacing: Theme.tightSpacing
                Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    font.bold: true
                    text: trackRow.modelData.title
                }
                Label {
                    visible: trackRow.modelData.artist.length > 0
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    color: Theme.textMuted
                    text: trackRow.modelData.artist
                }
                Label {
                    objectName: "analysisFilesState_" + trackRow.index
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: trackRow.modelData.files.map(file => root.stateText(file)).join(", ") + "."
                        + (trackRow.modelData.audioThere ? "" : " Its audio file is not on the stick either.")
                }
            }
        }
    }
}
