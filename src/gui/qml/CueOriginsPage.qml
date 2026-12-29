// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// "Cue Points Seabass Moved" (#192): the tracks with a cue point that
// Align Cue Points, Analyse again or another path of Seabass's moved and
// that is still where Seabass left it, each cue with where the DJ first
// put it. Chosen cues (a track's, or single ones) are staged, and the
// page's Put Back writes them at their first place, with a colour or name
// Seabass lost (CueOriginsController, PutBackCuesChange), backed up and undoable.
//
// A cue the DJ moved on a player since Seabass last moved it is listed
// dimmed and cannot be chosen: that place is the DJ's.
//
// Opened from Library Health's card for the whole stick, or from a
// track's details for that track alone (onlyFilePath), where every line
// of it is listed, those moved on a player since too.
Page {
    id: root
    property string stickLabel: ""
    property string hubLabel: ""
    required property string rekordboxPath
    required property string enginePath
    // One audio file only; empty for the whole stick.
    property string onlyFilePath: ""
    property var appSettingsController: null
    property var playbackController: null

    CueOriginsController {
        id: ownController
        onlyFilePath: root.onlyFilePath
    }
    // Lets a test hand the page a controller it has prepared.
    property QtObject controllerForTesting: null
    readonly property QtObject controller: root.controllerForTesting !== null ? root.controllerForTesting : ownController

    EditSessionHost {
        id: editHost
        feature: "cue-origins"
        saveLabel: "Put Back"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    // A place in the track: minutes, seconds and milliseconds.
    function formatMs(ms) {
        const whole = Math.max(0, Math.round(ms));
        const minutes = Math.floor(whole / 60000);
        const seconds = Math.floor((whole % 60000) / 1000);
        const millis = whole % 1000;
        return minutes + ":" + (seconds < 10 ? "0" : "") + seconds + "." + ("00" + millis).slice(-3);
    }
    // A cue without a colour (black, or rekordbox's number for one) is an
    // empty swatch.
    // A line about to go with its track's list.
    readonly property var noLine: ({id: "", standing: "", library: "", cue: "", name: "", colour: "", hot: false,
        firstMs: 0, nowMs: 0, offMs: 0, history: "", selected: false, sure: false, alsoName: "", alsoNameOn: false,
        alsoColour: "", alsoColourOn: false, colourNow: "", colourFirst: ""})
    function swatch(colour) {
        return colour.charAt(0) === "#" && colour !== "#000000" ? colour : "transparent";
    }
    function offText(offMs) {
        if (offMs === 0) {
            return "colour or name only";
        }
        return Math.abs(offMs) + " ms " + (offMs > 0 ? "later" : "earlier");
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { root.controller.scan(root.rekordboxPath, root.enginePath); }

    Component.onCompleted: root.controller.scan(root.rekordboxPath, root.enginePath)

    // What the rows of controls have to fit in (#616).
    readonly property real columnWidth: root.width - 2 * Theme.pageMargin

    // The picker's list: every track, then the playlists of tracks listed.
    readonly property var playlistPickerModel: [{name: "All tracks", count: ""}].concat(
        root.controller.playlistNames.map(n => ({name: n, count: root.controller.playlistTrackCounts[n] ?? 0})))

    header: ToolBar {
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
                stickLabel: root.stickLabel
                middleLabel: root.hubLabel
                title: "Cue Points Seabass Moved"
                backEnabled: !root.controller.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning && !(root.controller?.busy ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: Theme.pageMargin
        anchors.rightMargin: Theme.pageMargin
        spacing: Theme.tightSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "cueOriginsIntro"
            Layout.fillWidth: true
            Layout.topMargin: Theme.tightSpacing
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Before Seabass moves a cue point, it notes where you put it. These cue points are still where "
                + "Seabass left them: putting them back returns each to its first place, with a name or colour Seabass "
                + "lost. Names and colours you gave them since stay."
        }

        // The picker and the buttons go below the count where that would get
        // too little room beside them (#616).
        GridLayout {
            id: summaryRow
            objectName: "summaryRow"
            readonly property bool fits: root.columnWidth >= Theme.scaled(220) + columnSpacing + actions.oneLineWidth
            Layout.fillWidth: true
            columns: fits ? 2 : 1
            columnSpacing: Theme.rowSpacing
            rowSpacing: Theme.tightSpacing
            visible: root.controller.checked
            Label {
                textFormat: Text.PlainText
                objectName: "cueOriginsSummary"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.bold: true
                text: cueList.count === 0 ? "No cue point is away from where you put it."
                    : root.plural(root.controller.awayCount, "cue point", "cue points") + " Seabass moved in "
                      + root.plural(cueList.count, "track", "tracks")
                      + (root.controller.selectedCount > 0 ? ", " + root.controller.selectedCount + " chosen" : "")
            }
            WrappingRow {
                id: actions
                Layout.fillWidth: !summaryRow.fits
                Layout.preferredWidth: oneLineWidth
                PlaylistPickerCombo {
                    objectName: "playlistPicker"
                    readonly property real wantedWidth: Math.max(Theme.scaled(140), implicitWidth)
                    width: Math.min(wantedWidth, actions.width)
                    height: actions.lineHeight
                    visible: root.onlyFilePath.length === 0 && root.controller.playlistNames.length > 0
                    enabled: !root.controller.busy && root.controller.stagedCount === 0
                    model: root.playlistPickerModel
                    currentIndex: {
                        const at = root.controller.playlistNames.indexOf(root.controller.playlistName);
                        return at < 0 ? 0 : at + 1;
                    }
                    ToolTip.visible: hovered
                    ToolTip.text: "List the tracks of one playlist only"
                    onPlaylistPicked: (index, modelData) => {
                        root.controller.playlistName = index === 0 ? "" : modelData.name;
                    }
                }
                // Framed, as on Align Cue Points: one of them may begin a line, and
                // a flat button's words would stand off the page's left line.
                Button {
                    objectName: "selectAllButton"
                    height: actions.lineHeight
                    text: "Select All"
                    enabled: root.controller.stagedCount === 0 && root.controller.selectableCount > 0
                    onClicked: root.controller.selectAll(true)
                }
                Button {
                    objectName: "selectNoneButton"
                    height: actions.lineHeight
                    text: "Select None"
                    enabled: root.controller.stagedCount === 0 && root.controller.selectedCount > 0
                    onClicked: root.controller.selectAll(false)
                }
                Button {
                    objectName: "stageButton"
                    height: actions.lineHeight
                    text: root.controller.stagedCount > 0 ? "Unstage" : "Stage Selected"
                    icon.source: Theme.iconUrl("edit-undo")
                    icon.color: enabled ? Theme.text : Theme.textMuted
                    highlighted: root.controller.stagedCount === 0
                    enabled: !root.controller.busy && !root.controller.writing
                        && (root.controller.stagedCount > 0 || root.controller.selectedCount > 0)
                    ToolTip.visible: hovered
                    ToolTip.text: root.controller.stagedCount > 0
                        ? "Take back what is staged. Nothing was written."
                        : "Stage putting the chosen cue points back where you put them. Put Back writes it, backed up first."
                    onClicked: root.controller.stagedCount > 0 ? root.controller.unstage() : root.controller.stage()
                }
            }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "cueOriginsUnreadable"
            Layout.fillWidth: true
            visible: root.controller.checked && root.controller.unreadableRecords > 0
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: root.plural(root.controller.unreadableRecords, "track's record", "tracks' records")
                + " of where the cue points were first could not be read, and "
                + (root.controller.unreadableRecords === 1 ? "is" : "are") + " not listed."
        }

        Label {
            textFormat: Text.PlainText
            objectName: "cueOriginsError"
            Layout.fillWidth: true
            visible: root.controller.errorMessage.length > 0
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: root.controller.errorMessage
        }

        TabListView {
            id: cueList
            objectName: "cueOriginsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            // Room to scroll the last row clear of the Save overlay.
            bottomMargin: 80
            model: root.controller.tracks
            spacing: 2
            ScrollBar.vertical: ScrollBar {}

            delegate: Rectangle {
                id: trackRow
                required property int index
                required property string key
                required property string title
                required property string artist
                required property string artworkPath
                required property string format
                required property string libraryPath
                required property string sourceId
                required property string filePath
                required property var cues
                required property var lines
                required property int awayCount
                required property int selectedCount
                required property int sureCount
                required property int sureSelectedCount
                required property bool staged
                readonly property bool allChosen: trackRow.sureCount > 0 && trackRow.sureSelectedCount === trackRow.sureCount
                // One track's details open with its lines; the whole
                // stick's list opens with the tracks.
                property bool expanded: root.onlyFilePath.length > 0
                // The row's boxes, for TabListView's Tab and Shift+Tab, in
                // the order they appear on screen: the track's line first
                // and, while the row is open, each cue line's tick and its
                // name and colour boxes below it.
                readonly property var tabBoxes: {
                    const boxes = [trackTick, trackCover.playKey, expandButton];
                    if (trackRow.expanded) {
                        for (let k = 0; k < cueLines.count; ++k) {
                            const line = cueLines.itemAt(k);
                            if (line) {
                                boxes.push(...line.lineBoxes);
                            }
                        }
                    }
                    return boxes;
                }
                objectName: "cueOriginsRow_" + index
                width: ListView.view ? ListView.view.width : 0
                height: trackColumn.implicitHeight + 2 * Theme.tightSpacing
                radius: Theme.cornerRadius
                color: rowHover.hovered ? Theme.rowHover : Theme.surface
                HoverHandler { id: rowHover }

                // The track's line opens and closes it, not the arrow
                // alone. Under the line's own controls, which keep their
                // clicks, and right of the checkbox: off, that lets a
                // click through. The cue lines below are left out.
                MouseArea {
                    anchors.top: parent.top
                    anchors.right: parent.right
                    width: parent.width - trackColumn.x - trackTick.width
                    height: trackColumn.y + trackLine.height + Theme.tightSpacing / 2
                    onClicked: (mouse) => {
                        // The cover's play button lets a click through
                        // where the track has no file to play.
                        if (!trackCover.contains(mapToItem(trackCover, mouse.x, mouse.y))) {
                            trackRow.expanded = !trackRow.expanded;
                        }
                    }
                }

                ColumnLayout {
                    id: trackColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: Theme.tightSpacing
                    anchors.rightMargin: Theme.rowSpacing
                    spacing: Theme.tightSpacing

                    RowLayout {
                        id: trackLine
                        Layout.fillWidth: true
                        spacing: Theme.rowSpacing

                        SeabassCheckBox {
                            id: trackTick
                            objectName: "trackTick"
                            Keys.onTabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, 1)
                            Keys.onBacktabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, -1)
                            enabled: trackRow.sureCount > 0 && root.controller.stagedCount === 0 && !root.controller.busy
                                && !root.controller.writing
                            checked: trackRow.allChosen
                            ToolTip.visible: hovered
                            ToolTip.text: trackRow.staged ? "Staged: press Put Back to write it."
                                : trackRow.awayCount === 0 ? "Every cue point of this track was moved on a player since."
                                : trackRow.sureCount === 0 ? "Only names or colours differ. Open the track to choose them."
                                : "Choose every cue point of this track that Seabass moved."
                            onToggled: {
                                root.controller.setTrackSelected(trackRow.index, checked);
                                checked = Qt.binding(() => trackRow.allChosen);
                            }
                        }

                        // The cover plays the track (#133), the key shown
                        // while the pointer is on the cover.
                        PlayableCover {
                            id: trackCover
                            objectName: "rowCover"
                            tabRoute: (step) => cueList.focusNextBox(trackRow.index, step)
                            Layout.preferredWidth: Theme.iconSizeNormal
                            Layout.preferredHeight: Theme.iconSizeNormal
                            source: trackRow.artworkPath
                            playbackController: root.playbackController
                            playSource: ({format: trackRow.format, libraryPath: trackRow.libraryPath,
                                          sourceId: trackRow.sourceId})
                            playFilePath: trackRow.filePath
                            trackFilePath: trackRow.filePath
                            unavailableText: "No audio file on the stick for this track"
                            onPlayRequested: root.playbackController.load(trackRow.format, trackRow.libraryPath,
                                trackRow.sourceId, trackRow.filePath, trackRow.title, trackRow.artist,
                                trackRow.artworkPath, trackRow.cues)
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 1
                            Label {
                                textFormat: Text.PlainText
                                objectName: "rowTitle"
                                Layout.fillWidth: true
                                text: trackRow.title
                                font.bold: true
                                elide: Text.ElideRight
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                text: trackRow.artist
                                color: Theme.textMuted
                                elide: Text.ElideRight
                                visible: text.length > 0
                            }
                        }
                        StatusBadge {
                            objectName: "rowState"
                            label: trackRow.staged ? "Staged"
                                : trackRow.awayCount === 0 ? "Moved on a player since"
                                : root.plural(trackRow.awayCount, "cue point", "cue points") + " moved"
                            badgeColor: trackRow.staged ? Theme.good : Theme.textMuted
                        }
                        IconToolButton {
                            id: expandButton
                            objectName: "expandButton"
                            Keys.onTabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, 1)
                            Keys.onBacktabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, -1)
                            iconName: trackRow.expanded ? "arrow-down" : "arrow-right"
                            ToolTip.visible: hovered
                            ToolTip.text: trackRow.expanded ? "Hide the cue points" : "Show the cue points"
                            onClicked: trackRow.expanded = !trackRow.expanded
                        }
                    }

                    // A line a cue: which, where the DJ put it, where it
                    // is now and who moved it. One moved on a player since
                    // is dimmed and cannot be chosen.
                    Repeater {
                        id: cueLines
                        // By number, so a tick changes a line in place:
                        // made anew, the box pressed loses the keyboard.
                        model: trackRow.expanded ? trackRow.lines.length : 0
                        delegate: RowLayout {
                            id: cueLine
                            required property int index
                            readonly property var line: trackRow.lines[cueLine.index] ?? root.noLine
                            // The line's boxes, in the order Tab meets them,
                            // for the row's tabBoxes while the row is open.
                            readonly property var lineBoxes: [cueTickBox, alsoNameBox, alsoColourBox]
                            readonly property bool away: cueLine.line.standing === "away"
                            readonly property bool canChange: cueLine.away && root.controller.stagedCount === 0
                                && !root.controller.busy && !root.controller.writing
                            objectName: "cueLine_" + cueLine.line.id
                            Layout.fillWidth: true
                            spacing: Theme.rowSpacing
                            opacity: cueLine.away ? 1 : 0.5

                            SeabassCheckBox {
                                id: cueTickBox
                                objectName: "cueTick"
                                Keys.onTabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, 1)
                                Keys.onBacktabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, -1)
                                // Unticked by the keyboard, it stays until that leaves.
                                enabled: cueLine.away && (cueLine.line.sure || cueLine.line.selected || activeFocus)
                                    && root.controller.stagedCount === 0 && !root.controller.busy
                                    && !root.controller.writing
                                checked: cueLine.line.selected
                                ToolTip.visible: hovered
                                ToolTip.text: cueLine.away && !cueLine.line.sure
                                    ? "This cue point is where you put it. Choose its name or colour below."
                                    : cueLine.away ? "Choose this cue point to put it back."
                                    : "You moved this cue point on a player after Seabass did. That place is yours, "
                                      + "so it is not put back."
                                onToggled: {
                                    root.controller.setLineSelected(trackRow.index, cueLine.line.id, checked);
                                    checked = Qt.binding(() => cueLine.line.selected);
                                }
                            }
                            // The cover's column, so the cues line up
                            // under the track's title.
                            Item {
                                Layout.preferredWidth: Theme.iconSizeNormal
                                Layout.preferredHeight: 1
                            }
                            Rectangle {
                                objectName: "cueColour"
                                implicitWidth: Theme.scaled(10)
                                implicitHeight: Theme.scaled(10)
                                radius: cueLine.line.hot ? Theme.scaled(2) : Theme.scaled(5)
                                color: cueLine.line.colour.length > 0 ? cueLine.line.colour : Theme.textMuted
                            }
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 0
                                Label {
                                    objectName: "cueWhere"
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText  // a name may look like markup
                                    text: cueLine.line.library + ", " + cueLine.line.cue
                                        + (cueLine.line.name.length > 0 ? " \"" + cueLine.line.name + "\"" : "")
                                        + ": first at " + root.formatMs(cueLine.line.firstMs)
                                        + (cueLine.away ? ", now at " + root.formatMs(cueLine.line.nowMs) + " ("
                                                          + root.offText(cueLine.line.offMs) + ")"
                                                        : ", moved on a player since")
                                }
                                // The name or colour it has may be the
                                // DJ's own: a box each, off, for the first.
                                SeabassCheckBox {
                                    id: alsoNameBox
                                    objectName: "alsoName"
                                    Keys.onTabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, 1)
                                    Keys.onBacktabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, -1)
                                    Layout.fillWidth: true
                                    visible: text.length > 0
                                    text: cueLine.line.alsoName
                                    enabled: cueLine.canChange
                                    checked: cueLine.line.alsoNameOn
                                    onToggled: {
                                        root.controller.setLineLook(trackRow.index, cueLine.line.id, "name", checked);
                                        checked = Qt.binding(() => cueLine.line.alsoNameOn);
                                    }
                                }
                                RowLayout {
                                    visible: cueLine.line.alsoColour.length > 0
                                    spacing: Theme.tightSpacing
                                    SeabassCheckBox {
                                        id: alsoColourBox
                                        objectName: "alsoColour"
                                        Keys.onTabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, 1)
                                        Keys.onBacktabPressed: (event) => event.accepted = cueList.focusNextBox(trackRow.index, -1)
                                        text: cueLine.line.alsoColour
                                        enabled: cueLine.canChange
                                        checked: cueLine.line.alsoColourOn
                                        onToggled: {
                                            root.controller.setLineLook(trackRow.index, cueLine.line.id, "colour", checked);
                                            checked = Qt.binding(() => cueLine.line.alsoColourOn);
                                        }
                                    }
                                    Rectangle {
                                        objectName: "colourNow"
                                        implicitWidth: Theme.scaled(14)
                                        implicitHeight: Theme.scaled(14)
                                        radius: Theme.scaled(2)
                                        color: root.swatch(cueLine.line.colourNow)
                                        border.color: Theme.textMuted
                                    }
                                    Label {
                                        textFormat: Text.PlainText
                                        text: "to"
                                        color: Theme.textMuted
                                    }
                                    Rectangle {
                                        objectName: "colourFirst"
                                        implicitWidth: Theme.scaled(14)
                                        implicitHeight: Theme.scaled(14)
                                        radius: Theme.scaled(2)
                                        color: root.swatch(cueLine.line.colourFirst)
                                        border.color: Theme.textMuted
                                    }
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "cueHistory"
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                    text: cueLine.line.history
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                }
                            }
                        }
                    }
                }
            }

            EmptyState {
                objectName: "cueOriginsEmptyState"
                anchors.centerIn: parent
                visible: root.controller.checked && !root.controller.busy && cueList.count === 0
                iconName: "checkmark"
                tone: "good"
                text: root.onlyFilePath.length > 0 ? "Seabass has not moved a cue point of this track."
                                                   : "Every cue point is where you put it."
                detail: root.onlyFilePath.length > 0 ? ""
                    : "Cue points Seabass moved are listed here until they are put back or you move them on a player."
            }
        }
    }

    BusyOverlay {
        objectName: "cueOriginsBusyOverlay"
        anchors.fill: parent
        busy: root.controller.busy
        current: root.controller.scanCurrent
        total: root.controller.scanTotal
        label: "Reading where the cue points were first..."
        currentItem: root.controller.scanLabel
        cancellable: true
        onCancelRequested: root.controller.cancelScan()
    }
}
