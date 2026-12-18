// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Maintain's "Align Cue Points": the tracks with a cue point that is a
// little off the beat grid of its own library. How little is the slider's
// word: a cue point further from its beat than that was put there on
// purpose, and is neither listed nor moved. Ticking a track stages its
// listed cue points, unticking unstages them, and the page's Save moves the
// staged cue points onto their beats (CueAlignmentController,
// AlignCuesChange).
//
// A track whose cue points are all off by one amount is listed and cannot
// be ticked: its grid is more likely shifted than its cues misplaced, and
// moving the cues onto it would move them all off the music.
//
// A row's tick is its staging (#225): ticked, its listed cue points are
// staged onto their nearest beats; a cue placed by hand ticks its row.
// Its highlight is the selection, apart from the tick: Stage Selected
// stages the highlighted rows.
//
// A row opens (#203; a click anywhere on its line, #225) to show each listed cue point on the track's own
// beat grid (AlignCueTile), where a click places it on a beat, staged with
// the rest. The focus, and so what the arrow keys do, is in one of two
// places. On a row: Space opens or closes it, Right opens it, Left closes
// it, Up and Down go to the row before or after (Shift extends the
// highlight, Ctrl+Space toggles it). Tab walks the row's tick, then the
// tiles of an open row, then the next row's tick; Shift+Tab walks back.
// On the tick, Right and Left open and close the row too. In a tile: Left
// and Right pick a beat, Enter places the cue on it, Delete takes that
// back, Escape goes back to the row. The first tile's Shift+Tab goes to
// the row's tick, the last tile's Tab to the next row's tick.
Page {
    id: root
    required property string stickLabel
    property string hubLabel: ""
    required property string rekordboxPath
    required property string enginePath
    property var appSettingsController: null
    property var playbackController: null

    CueAlignmentController {
        id: ownController
    }
    // Lets a test hand the page a controller it has prepared.
    property QtObject controllerForTesting: null
    readonly property QtObject controller: root.controllerForTesting !== null ? root.controllerForTesting : ownController

    EditSessionHost {
        id: editHost
        onBackupLocationDeclined: editHost.requestLeave(() => root.StackView.view.pop())
        feature: "align-cues"
        saveLabel: "Align"
        quietCleanSaves: true
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    function formatLabel(format) {
        if (format === "engine") return "Engine OS";
        if (format === "onelibrary") return "OneLibrary";
        return "DeviceLibrary";
    }
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    // The open rows, by key: kept here, so that a row read again (after a
    // save, a new tolerance) stays open.
    property var expandedKeys: ({})
    function isExpanded(key) {
        return root.expandedKeys[key] === true;
    }
    function setExpanded(key, open) {
        const keys = Object.assign({}, root.expandedKeys);
        if (open) {
            keys[key] = true;
        } else {
            delete keys[key];
        }
        root.expandedKeys = keys;
    }
    readonly property bool allExpanded: {
        const count = alignList.count;
        if (count === 0) {
            return false;
        }
        for (let i = 0; i < count; ++i) {
            if (root.expandedKeys[root.controller.tracks.get(i).key] !== true) {
                return false;
            }
        }
        return true;
    }
    function expandAll(open) {
        const keys = {};
        if (open) {
            for (let i = 0; i < alignList.count; ++i) {
                keys[root.controller.tracks.get(i).key] = true;
            }
        }
        root.expandedKeys = keys;
    }
    // The highlighted rows, by key (#225): what Stage Selected stages.
    // Not the tick: highlighting stages nothing. A click highlights one
    // row, Ctrl+click adds or drops one, Shift+click takes the range from
    // the last row clicked; Up and Down move it, Shift+Up and Shift+Down
    // extend it, Ctrl+Space toggles the focused row.
    property var selectedKeys: ({})
    property int selectionAnchor: -1
    function isSelected(key) {
        return root.selectedKeys[key] === true;
    }
    function keyAt(index) {
        return root.controller.tracks.get(index).key;
    }
    function selectOnly(index) {
        const keys = {};
        keys[root.keyAt(index)] = true;
        root.selectedKeys = keys;
        root.selectionAnchor = index;
    }
    function toggleSelected(index) {
        const keys = Object.assign({}, root.selectedKeys);
        const key = root.keyAt(index);
        if (keys[key] === true) {
            delete keys[key];
        } else {
            keys[key] = true;
        }
        root.selectedKeys = keys;
        root.selectionAnchor = index;
    }
    function selectRange(index) {
        const from = root.selectionAnchor >= 0 ? root.selectionAnchor : index;
        const keys = {};
        for (let i = Math.min(from, index); i <= Math.max(from, index); ++i) {
            keys[root.keyAt(i)] = true;
        }
        root.selectedKeys = keys;
    }
    function selectAll() {
        const keys = {};
        for (let i = 0; i < alignList.count; ++i) {
            keys[root.keyAt(i)] = true;
        }
        root.selectedKeys = keys;
    }
    function selectNone() {
        root.selectedKeys = {};
        root.selectionAnchor = -1;
    }
    readonly property var selectedRows: {
        const keys = root.selectedKeys;
        const out = [];
        for (let i = 0; i < alignList.count; ++i) {
            if (keys[root.keyAt(i)] === true) {
                out.push(i);
            }
        }
        return out;
    }
    // Up or Down from a row: the highlight goes with the focus, or with
    // Shift grows from where it started.
    function stepTo(index, extend) {
        if (index < 0 || index >= alignList.count) {
            return;
        }
        if (extend) {
            root.selectRange(index);
        } else {
            root.selectOnly(index);
        }
        root.focusRow(index);
    }

    function focusRow(index) {
        if (index < 0 || index >= alignList.count) {
            return;
        }
        alignList.positionViewAtIndex(index, ListView.Contain);
        const item = alignList.itemAtIndex(index);
        if (item) {
            item.forceActiveFocus();
        }
    }

    Component.onCompleted: root.controller.scan(root.rekordboxPath, root.enginePath)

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
                title: "Align Cue Points"
                backEnabled: !root.controller.writing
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
            objectName: "alignIntro"
            Layout.fillWidth: true
            Layout.topMargin: Theme.tightSpacing
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Cue points that sit a little off the beat grid of their own library. Aligning moves them onto "
                + "the nearest beat."
        }

        // The tolerance: how far off its beat a cue point may be and
        // still be listed. Filters what was read; nothing is read again.
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            Label {
                text: "Off the beat by up to"
                color: Theme.textMuted
            }
            Slider {
                id: toleranceSlider
                objectName: "toleranceSlider"
                Layout.preferredWidth: Theme.scaled(260)
                from: 2
                to: root.controller.maximumToleranceMs
                stepSize: 1
                snapMode: Slider.SnapAlways
                // What is staged was staged at this tolerance.
                enabled: root.controller.stagedCount === 0 && !root.controller.busy
                value: root.controller.toleranceMs
                onMoved: root.controller.toleranceMs = Math.round(value)
                Accessible.name: "How far off the beat, in milliseconds"
            }
            Label {
                objectName: "toleranceLabel"
                text: root.controller.toleranceMs + " ms"
                Layout.preferredWidth: Theme.scaled(56)
            }
            Item { Layout.fillWidth: true }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            visible: root.controller.checked
            Label {
                objectName: "alignSummary"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.bold: true
                text: alignList.count === 0
                    ? "No cue point is off its beat by " + root.controller.toleranceMs + " ms or less."
                    : root.plural(root.controller.cuePointCount, "cue point", "cue points") + " off the beat in "
                      + root.plural(alignList.count, "track", "tracks")
                      + (root.controller.tickedCount > 0 ? ", " + root.controller.tickedCount + " ticked" : "")
            }
        }

        // Five buttons, each its own (#225): the highlight (Select All,
        // Select None), the highlighted rows (Stage Selected), every row
        // (Move All Onto Nearest Beat, Unstage All).
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            visible: root.controller.checked && alignList.count > 0
            Button {
                objectName: "expandAllButton"
                flat: true
                text: root.allExpanded ? "Collapse All" : "Expand All"
                enabled: alignList.count > 0
                onClicked: root.expandAll(!root.allExpanded)
            }
            Item { Layout.fillWidth: true }
            Button {
                objectName: "selectAllButton"
                flat: true
                text: "Select All"
                enabled: root.selectedRows.length < alignList.count
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Highlight every row, for Stage Selected. Nothing is ticked or staged."
                onClicked: root.selectAll()
            }
            Button {
                objectName: "selectNoneButton"
                flat: true
                text: "Select None"
                enabled: root.selectedRows.length > 0
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Take the highlight off every row. What is ticked stays ticked."
                onClicked: root.selectNone()
            }
            Button {
                objectName: "stageSelectedButton"
                text: "Stage Selected"
                enabled: !root.controller.busy && !root.controller.writing && root.selectedRows.length > 0
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Stage the listed cue points of the highlighted rows onto their nearest beats. A cue point "
                    + "placed by hand stays where it was placed."
                onClicked: root.controller.moveRowsOntoNearestBeat(root.selectedRows)
            }
            Button {
                objectName: "moveAllButton"
                text: "Move All Onto Nearest Beat"
                highlighted: root.controller.stagedCount === 0
                enabled: !root.controller.busy && !root.controller.writing
                    && root.controller.tickedCount < root.controller.tickableCount
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Stage every listed cue point onto its nearest beat, in every track that can be moved, "
                    + "highlighted or not. A cue point placed by hand stays where it was placed. Align writes it, "
                    + "backed up first."
                onClicked: root.controller.moveAllOntoNearestBeat()
            }
            Button {
                objectName: "unstageAllButton"
                flat: true
                text: "Unstage All"
                enabled: !root.controller.busy && !root.controller.writing && root.controller.stagedCount > 0
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Take back everything staged here, in every row. Nothing was written."
                onClicked: root.controller.unstage()
            }
        }

        Label {
            objectName: "alignError"
            Layout.fillWidth: true
            visible: root.controller.errorMessage.length > 0
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: root.controller.errorMessage
        }

        TabListView {
            id: alignList
            objectName: "alignList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            // Room to scroll the last row clear of the Save overlay.
            bottomMargin: 80 + PlayerBarSpace.height
            model: root.controller.tracks
            spacing: 2
            boxOfRow: (index) => itemAtIndex(index)?.currentBoxes() ?? null
            // Which rows can take the keyboard, from the model, so a long
            // list is walked over without making rows to look at them: a
            // track whose cue points are all off by the same amount has
            // its tick disabled, and is passed over.
            rowUsable: (index) => {
                if (root.controller.busy || root.controller.writing) {
                    return false;
                }
                const t = root.controller.tracks.get(index);
                return t && !t.sameOffset;
            }
            ScrollBar.vertical: ScrollBar {}

            delegate: Rectangle {
                id: alignRow
                required property int index
                required property string key
                required property string format
                required property string title
                required property string artist
                required property int offCount
                required property int largestOffMs
                required property string detail
                required property bool sameOffset
                required property bool libraryOffset
                required property bool ticked
                required property bool staged
                required property string sourceId
                required property string libraryPath
                required property real durationMs
                required property var cuePoints
                readonly property bool expanded: root.isExpanded(key)
                objectName: "alignRow_" + key
                width: ListView.view ? ListView.view.width : 0
                height: rowColumn.implicitHeight + 2 * Theme.tightSpacing
                radius: Theme.cornerRadius
                readonly property bool highlighted: root.isSelected(key)
                color: alignRow.highlighted ? Theme.mix(Theme.surface, Theme.accent, 0.22)
                    : rowHover.hovered || alignRow.expanded ? Theme.rowHover : Theme.surface
                border.width: alignRow.activeFocus ? 2 : 0
                border.color: Theme.accent
                // Tab meets the row's tick (and its tiles), not the row: the
                // tick opens (Right) and closes (Left) the row too.
                activeFocusOnTab: false
                HoverHandler { id: rowHover }
                // The boxes Tab meets in this row, in order, for TabListView:
                // the tick, then the tiles of an open row. A function, as
                // the tiles are made when the row opens.
                function currentBoxes() {
                    const boxes = [rowTickBox];
                    if (alignRow.expanded) {
                        for (let i = 0; i < tileRepeater.count; ++i) {
                            const tile = tileRepeater.itemAt(i);
                            if (tile) {
                                boxes.push(tile);
                            }
                        }
                    }
                    return boxes;
                }

                function tileHasFocus() {
                    for (let i = 0; i < tileRepeater.count; ++i) {
                        const tile = tileRepeater.itemAt(i);
                        if (tile && tile.activeFocus) {
                            return true;
                        }
                    }
                    return false;
                }

                function focusTile(i) {
                    const tile = tileRepeater.itemAt(i);
                    if (tile) {
                        tile.forceActiveFocus();
                        return true;
                    }
                    return false;
                }
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_Space && (event.modifiers & Qt.ControlModifier)) {
                        root.toggleSelected(alignRow.index);
                    } else if (event.key === Qt.Key_Space) {
                        root.setExpanded(alignRow.key, !alignRow.expanded);
                    } else if (event.key === Qt.Key_Right) {
                        root.setExpanded(alignRow.key, true);
                    } else if (event.key === Qt.Key_Left) {
                        root.setExpanded(alignRow.key, false);
                    } else if (event.key === Qt.Key_Down) {
                        root.stepTo(alignRow.index + 1, (event.modifiers & Qt.ShiftModifier) !== 0);
                    } else if (event.key === Qt.Key_Up) {
                        root.stepTo(alignRow.index - 1, (event.modifiers & Qt.ShiftModifier) !== 0);
                    } else if (event.key === Qt.Key_Tab) {
                        // The row's own boxes first (its tick, then its tiles).
                        if (!(rowTickBox.enabled && rowTickBox.visible)
                            && !(alignRow.expanded && alignRow.focusTile(0))) {
                            alignList.focusNextBox(alignRow.index, 1);
                        } else if (rowTickBox.enabled && rowTickBox.visible) {
                            rowTickBox.forceActiveFocus(Qt.TabFocusReason);
                        }
                    } else if (event.key === Qt.Key_Backtab) {
                        alignList.focusNextBox(alignRow.index, -1);
                    } else {
                        return;
                    }
                    event.accepted = true;
                }

                // A click anywhere on the row's own line (#225), not on its
                // checkbox, arrow or a tile, opens and closes it: under
                // them, so they keep their clicks.
                MouseArea {
                    objectName: "rowClickArea"
                    x: 0
                    y: 0
                    width: parent.width
                    height: rowColumn.y + rowLayout.height
                    cursorShape: Qt.PointingHandCursor
                    onClicked: (mouse) => {
                        alignRow.forceActiveFocus();
                        if (mouse.modifiers & Qt.ControlModifier) {
                            root.toggleSelected(alignRow.index);
                        } else if (mouse.modifiers & Qt.ShiftModifier) {
                            root.selectRange(alignRow.index);
                        } else {
                            root.selectOnly(alignRow.index);
                            root.setExpanded(alignRow.key, !alignRow.expanded);
                        }
                    }
                }

                ColumnLayout {
                    id: rowColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.tightSpacing
                    anchors.leftMargin: Theme.tightSpacing
                    anchors.rightMargin: Theme.rowSpacing
                    spacing: Theme.tightSpacing

                    RowLayout {
                        id: rowLayout
                        Layout.fillWidth: true
                        spacing: Theme.rowSpacing

                        IconToolButton {
                            objectName: "rowExpander"
                            focusPolicy: Qt.NoFocus
                            implicitWidth: Theme.scaled(24)
                            implicitHeight: Theme.scaled(24)
                            iconSize: Theme.iconSizeSmall * 0.75
                            iconColor: Theme.textMuted
                            iconName: alignRow.expanded ? "arrow-down" : "arrow-right"
                            text: alignRow.expanded ? "Close" : "Open"
                            Accessible.name: alignRow.expanded ? "Close " + alignRow.title : "Open " + alignRow.title
                            ToolTip.visible: hovered
                            ToolTip.text: alignRow.expanded ? "Hide the beat grid (Left)"
                                                            : "Show the cue points on the beat grid (Right)"
                            onClicked: {
                                // Closing destroys the tiles: a focused tile
                                // hands the focus to the row's tick first.
                                if (alignRow.expanded && alignRow.tileHasFocus()) {
                                    (rowTickBox.enabled ? rowTickBox : alignRow).forceActiveFocus(Qt.TabFocusReason);
                                }
                                root.setExpanded(alignRow.key, !alignRow.expanded);
                            }
                        }

                        SeabassCheckBox {
                            id: rowTickBox
                            objectName: "rowTick"
                            Keys.onTabPressed: (event) => event.accepted = alignList.focusNextBox(alignRow.index, 1)
                            Keys.onBacktabPressed: (event) => event.accepted = alignList.focusNextBox(alignRow.index, -1)
                            Keys.onRightPressed: (event) => {
                                root.setExpanded(alignRow.key, true);
                                event.accepted = true;
                            }
                            Keys.onLeftPressed: (event) => {
                                root.setExpanded(alignRow.key, false);
                                event.accepted = true;
                            }
                            enabled: !alignRow.sameOffset && !root.controller.busy && !root.controller.writing
                            checked: alignRow.ticked
                            ToolTip.visible: hovered
                            ToolTip.text: alignRow.libraryOffset
                                ? "Off by exactly what this MP3 sits apart in rekordbox and in Engine: one library holds "
                                  + "the other's number. Sync Cue Points puts that right; the nearest beat would not."
                                : alignRow.sameOffset
                                ? "Every cue point of this track is off by the same amount: its beat grid is more likely "
                                  + "shifted than its cue points misplaced, so they are not moved."
                                : alignRow.staged ? "Staged: press Align to write it. Untick to take it back."
                                : "Tick to stage moving the cue points listed here onto their nearest beats."
                            onToggled: {
                                root.controller.setTicked(alignRow.index, checked);
                                checked = Qt.binding(() => alignRow.ticked);
                            }
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Theme.tightSpacing
                                Label {
                                    objectName: "rowTitle"
                                    text: alignRow.title
                                    elide: Text.ElideRight
                                    Layout.maximumWidth: implicitWidth
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                }
                                StatusBadge {
                                    objectName: "rowState"
                                    label: alignRow.libraryOffset ? "Off by the MP3's offset, " + alignRow.largestOffMs + " ms"
                                        : alignRow.sameOffset ? "All off by " + alignRow.largestOffMs + " ms"
                                        : alignRow.staged ? "Staged"
                                        : root.plural(alignRow.offCount, "cue point", "cue points") + ", up to "
                                          + alignRow.largestOffMs + " ms"
                                    badgeColor: alignRow.sameOffset ? Theme.warnText : alignRow.staged ? Theme.good : Theme.textMuted
                                    tooltipText: alignRow.libraryOffset
                                        ? "One library holds the other's number for this cue point. Sync Cue Points "
                                          + "finds which and puts it right."
                                        : alignRow.sameOffset
                                        ? "The beat grid looks shifted. Analysing the track again, or copying rekordbox's "
                                          + "beat grid, is the way to put that right."
                                        : alignRow.detail
                                }
                                Item { Layout.fillWidth: true }
                            }
                            Label {
                                objectName: "rowDetail"
                                Layout.fillWidth: true
                                text: alignRow.artist.length > 0 ? alignRow.artist + ": " + alignRow.detail : alignRow.detail
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                elide: Text.ElideRight
                            }
                        }
                        Label {
                            objectName: "rowFormat"
                            text: root.formatLabel(alignRow.format)
                            color: Theme.textMuted
                            font.pointSize: Theme.fontTiny
                        }
                    }

                    // Open: each listed cue point on the beat grid.
                    GridLayout {
                        id: tiles
                        visible: alignRow.expanded
                        Layout.fillWidth: true
                        Layout.leftMargin: Theme.scaled(24) + Theme.rowSpacing
                        Layout.bottomMargin: Theme.tightSpacing
                        columns: width >= 2 * Theme.scaled(360) + Theme.rowSpacing ? 2 : 1
                        columnSpacing: Theme.rowSpacing
                        rowSpacing: Theme.tightSpacing
                        Repeater {
                            id: tileRepeater
                            // A count, not the list: a placement changes the
                            // list, and the tiles (their focus, the beat
                            // picked) stay.
                            model: alignRow.expanded ? alignRow.cuePoints.length : 0
                            AlignCueTile {
                                required property int index
                                objectName: "cueTile_" + index
                                Layout.fillWidth: true
                                Layout.preferredWidth: 1
                                point: alignRow.cuePoints[index]
                                rowIndex: alignRow.index
                                format: alignRow.format
                                libraryPath: alignRow.libraryPath
                                sourceId: alignRow.sourceId
                                durationMs: alignRow.durationMs
                                playbackController: root.playbackController
                                controller: root.controller
                                placeable: !alignRow.sameOffset && !root.controller.writing
                                onBackRequested: alignRow.forceActiveFocus()
                                onTabRequested: (forward) => alignList.focusNextBox(alignRow.index, forward ? 1 : -1)
                            }
                        }
                    }
                }
            }

            EmptyState {
                objectName: "alignEmptyState"
                anchors.centerIn: parent
                visible: root.controller.checked && !root.controller.busy && alignList.count === 0
                iconName: "checkmark"
                tone: "good"
                text: root.controller.tracksMeasured === 0 ? "No track here has both cue points and a beat grid."
                                                           : "Every cue point is on its beat, or far from one."
                detail: root.controller.tracksMeasured === 0 ? ""
                    : root.plural(root.controller.tracksMeasured, "track", "tracks") + " with cue points checked. "
                      + "Move the slider to look further from the beat."
            }
        }
    }

    BusyOverlay {
        objectName: "alignBusyOverlay"
        anchors.fill: parent
        busy: root.controller.busy
        current: root.controller.scanCurrent
        total: root.controller.scanTotal
        label: "Measuring cue points against the beat grids..."
        currentItem: root.controller.scanLabel
        cancellable: true
        onCancelRequested: root.controller.cancelScan()
    }
}
