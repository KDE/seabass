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
// what it found when stopped stays listed.
//
// Repair makes new ones from the audio with Analyse again, which keeps the
// cue points that can still be read and names the tracks where some may be
// missing. They are staged, and written by this page's Save.
Page {
    id: root
    property string stickLabel: ""
    required property string rekordboxPath
    property string enginePath: ""
    // Analyse again is Experimental; Main.qml binds the app's setting.
    property bool experimentalFeaturesEnabled: false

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

    TrackImportController {
        id: ownRepairer
        experimentalEnabled: root.experimentalFeaturesEnabled
    }
    property QtObject repairerForTesting: null
    readonly property QtObject repairer: root.repairerForTesting !== null ? root.repairerForTesting : ownRepairer
    readonly property bool repairing: root.repairer?.busy ?? false
    // A save, an undo or a restore wrote to the stick since the check.
    readonly property bool outdated: root.controller?.outdated ?? false
    onOutdatedChanged: {
        if (root.outdated) {
            root.outcome = null;
        }
    }
    // What the last repair came to, until the next check: {analysed,
    // unreadable, left}. Repair first does the tracks whose files can be
    // read, then asks about the others.
    property var outcome: null

    // Those the check found, and those Library Health came across by itself.
    readonly property var met: root.controller?.met ?? []
    readonly property var tracks: (root.outdated ? [] : root.controller?.broken ?? []).concat(root.met)
    // The tracks whose audio is there to analyse.
    readonly property var repairable: root.tracks.filter(track => track.audioThere)
    readonly property bool canRepair: !root.busy && root.repairable.length > 0

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    // A list the hub has already is as old as the hub's.
    readonly property bool showsReadBelow: root.sharedController !== null && root.checked
    readonly property var ownEdits: editHost
    // Its repairs are staged as Browse's edits, so those that waited before
    // this page opened are counted: Read Again would discard them too.
    property int stagedByOthers: 0
    function countStagedByOthers() { root.stagedByOthers = editHost.ownPendingCount; }
    // After EditSessionHost has opened the session: none is staged before.
    Component.onCompleted: Qt.callLater(root.countStagedByOthers)
    function readAgain() { root.check(); }

    function check() {
        root.outcome = null;
        root.controller.scan(root.rekordboxPath);
    }
    function repair() {
        root.outcome = null;
        root.repairer.repairAnalyses(root.rekordboxPath, root.enginePath, root.repairable.map(track => track.filePath));
    }
    function outcomeText(outcome) {
        const ready = outcome.analysed === 0 ? "No track could be repaired."
            : outcome.analysed === 1 ? "New analysis files for 1 track are ready. Save writes them."
                                     : "New analysis files for " + outcome.analysed + " tracks are ready. Save writes them.";
        if (outcome.left.length === 0) {
            return ready;
        }
        return ready + " Left as they are:" + outcome.left.map(track => "\n" + track.name + ": " + track.why).join("")
            + (outcome.left.some(track => track.exportAgain)
               ? "\nExporting a track from rekordbox again can bring a damaged or unreadable analysis file back." : "");
    }
    Connections {
        target: root.repairer
        function onReanalysisReady() {
            const now = root.repairer.lastReanalysis;
            // After the question: added to what the first part came to.
            const before = root.outcome;
            const kept = before === null ? [] : before.left.filter(track => !track.unreadable);
            root.outcome = {analysed: now.analysed + (before === null ? 0 : before.analysed),
                            unreadable: now.unreadableTracks ?? 0, left: kept.concat(now.leftAloneTracks ?? [])};
            if (root.outcome.unreadable > 0) {
                replaceDialog.open();
            }
        }
    }

    ReplaceUnreadableDialog {
        id: replaceDialog
        objectName: "analysisFilesReplaceDialog"
        tracks: root.outcome?.unreadable ?? 0
        onAccepted: root.repairer.replaceUnreadableAnalyses()
    }

    EditSessionHost {
        id: editHost
        objectName: "analysisFilesEditHost"
        feature: "addcue"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }
    Connections {
        target: editHost
        // Dropped instead of saved: nothing is ready any more.
        function onDirtyChanged() {
            if (!editHost.dirty) {
                root.stagedByOthers = 0;
                root.outcome = null;
            }
        }
    }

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
                backEnabled: !editHost.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.rowSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "analysisFilesIntro"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "A track's beat grid, waveforms and rekordbox cue points are in its analysis files. A pulled stick or "
                + "worn flash can leave one damaged, and a player then shows no grid or waveform for the track. "
                + "This check reads every one of them and changes nothing. Repair makes new ones from the audio, and new "
                + "grids and waveforms for the same tracks in the Engine library."
        }
        RowLayout {
            spacing: Theme.rowSpacing
            Button {
                objectName: "analysisFilesScanButton"
                text: root.busy ? "Stop" : root.checked && !root.outdated ? "Check Again" : "Check All Tracks"
                enabled: root.rekordboxPath.length > 0 && !root.repairing && !editHost.writing
                onClicked: root.busy ? root.controller.stop() : root.check()
            }
            Button {
                objectName: "analysisFilesRepairButton"
                visible: root.repairing || root.canRepair
                text: root.repairing ? "Cancel Repair"
                    : root.repairable.length === 1 ? "Repair 1 Track..." : "Repair " + root.repairable.length + " Tracks..."
                enabled: root.repairing || (root.experimentalFeaturesEnabled && !editHost.writing)
                onClicked: {
                    if (root.repairing) {
                        root.repairer.cancel();
                    } else {
                        root.repair();
                    }
                }
            }
            Button {
                objectName: "analysisFilesRepairUnreadableButton"
                visible: !root.repairing && (root.outcome?.unreadable ?? 0) > 0
                text: "Repair Unreadable..."
                enabled: root.experimentalFeaturesEnabled && !editHost.writing
                onClicked: replaceDialog.open()
            }
            ExperimentalBadge {
                visible: root.canRepair
            }
            ProgressTrack {
                objectName: "analysisFilesProgress"
                barHeight: 8
                visible: root.busy || root.repairing
                Layout.preferredWidth: 240
                indeterminate: root.busy && (root.controller?.scanTotal ?? 0) === 0
                to: root.busy ? Math.max(1, root.controller?.scanTotal ?? 1) : 1
                value: root.busy ? root.controller?.scanCurrent ?? 0 : root.repairer?.progressFraction ?? 0
            }
            Label {
                textFormat: Text.PlainText
                visible: root.busy && (root.controller?.scanTotal ?? 0) > 0
                color: Theme.textMuted
                text: (root.controller?.scanCurrent ?? 0) + " of " + (root.controller?.scanTotal ?? 0) + " tracks"
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "analysisFilesError"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: {
                const check = root.controller?.errorMessage ?? "";
                return check.length > 0 ? check : root.repairer?.errorMessage ?? "";
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "analysisFilesRepairNote"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: {
                if (root.outdated && root.met.length === 0) {
                    return "The stick was written to since this check. Check again to see what is broken now.";
                }
                if (root.outcome !== null) {
                    return root.outcomeText(root.outcome);
                }
                return !root.experimentalFeaturesEnabled && root.canRepair
                    ? "Repair is an experimental feature. Switch on experimental features in Preferences to use it." : "";
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "analysisFilesSummary"
            visible: root.checked && !root.busy && !root.outdated
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: {
                const checkedCount = root.controller?.checkedCount ?? 0;
                const trackCount = root.controller?.trackCount ?? 0;
                const read = root.controller?.stopped
                    ? "Stopped after " + checkedCount + " of " + trackCount + " tracks. "
                    : trackCount === 1 ? "One track checked. " : trackCount + " tracks checked. ";
                const found = root.brokenCount === 0 ? (root.met.length === 0 ? "No broken analysis files found." : "")
                    : root.brokenCount === 1 ? "One has a broken analysis file."
                                             : root.brokenCount + " have broken analysis files.";
                return (read + found + (root.unreadLibraries.length > 0
                    ? " " + root.unreadLibraries.join(" and ") + " could not be read, so its tracks were not checked." : "")).trim();
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "analysisFilesMet"
            visible: root.met.length > 0 && !root.busy
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: (root.met.length === 1
                    ? "Seabass could not read the cue points of 1 track: its analysis file is broken."
                    : "Seabass could not read the cue points of " + root.met.length + " tracks: their analysis files are broken.")
                + (root.controller?.stopped || !root.checked || root.outdated
                    ? " There may be more. Check All Tracks finds them." : "")
        }
        ListView {
            id: list
            objectName: "analysisFilesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            bottomMargin: Theme.pageEndCushion
            spacing: Theme.sectionSpacing
            model: root.tracks
            ScrollBar.vertical: BigScrollBar {}
            delegate: ColumnLayout {
                id: trackRow
                required property var modelData
                required property int index
                width: ListView.view.width
                spacing: Theme.tightSpacing
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    font.bold: true
                    text: trackRow.modelData.title
                }
                Label {
                    textFormat: Text.PlainText
                    visible: trackRow.modelData.artist.length > 0
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    color: Theme.textMuted
                    text: trackRow.modelData.artist
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "analysisFilesState_" + trackRow.index
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: (trackRow.modelData.files === undefined ? "Its cue points could not be read."
                            : trackRow.modelData.files.map(file => root.stateText(file)).join(", ") + ".")
                        + (trackRow.modelData.audioThere ? "" : " Its audio file is not on the stick either.")
                }
            }
        }
    }
}
