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
// moving the cues onto it would move them all off the music. Nor can one
// off by its MP3's offset between the libraries, which is Sync Cue Points'
// to put right. Such a row says why on a line of its own (#393): a greyed
// tick takes no hover, so its tooltip alone was never seen. Select All
// and Align, with no row shown that can be ticked, are greyed and say why
// too, never a click that does nothing.
//
// A row's tick is its staging (#225): ticked, its listed cue points are
// staged onto their nearest beats; a cue placed by hand ticks its row.
// A checklist: the ticks are the only selection, and Select All and Select
// None set them. No row is highlighted. The playlist picker only chooses
// what is shown: the ticks, and what Align writes, go over every playlist.
//
// A row opens (#203; a click anywhere on its line, #225) to show each listed cue point on the track's own
// beat grid (AlignCueTile), where a click places it on a beat, staged with
// the rest. The focus, and so what the arrow keys do, is in one of two
// places. On a row: Space opens or closes it, Right opens it, Left closes
// it, Up and Down go to the row before or after. Tab walks the row's tick, then the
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
        feature: "align-cues"
        saveLabel: "Align"
        quietCleanSaves: true
        // Up from the start, saying what it waits for (#393): a tick, or,
        // with no row shown that can be ticked, nothing at all; with no
        // row shown, the empty list's own words.
        saveBlockedText: !root.controller.checked || root.controller.busy || root.controller.stagedCount > 0 ? ""
            : alignList.count === 0 ? "Nothing is listed to align"
            : root.shownTickableCount > 0 ? "Tick a track first" : "Nothing here can be aligned"
        saveBlockedToolTip: alignList.count === 0 ? root.emptyText
            : root.shownTickableCount > 0 ? "Show the first track that can be ticked"
            : "No track shown can be ticked: each row says why."
        onSaveBlockedClicked: {
            const first = root.firstTickableRow();
            if (first >= 0) {
                root.focusByKeyboard = true;
                root.focusRow(first);
            }
        }
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    readonly property string playlistName: root.controller.playlistName ?? ""
    // The picker's list: every track, then the playlists of tracks listed.
    readonly property var playlistPickerModel: [{name: "All tracks", count: ""}].concat(
        (root.controller.playlistNames ?? []).map(n =>
            ({name: n, count: root.controller.playlistTrackCounts[n] ?? 0})))

    function formatLabel(format) { return FormatLabels.label(format); }
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    // What the empty list says, and Align's tooltip with it.
    readonly property string emptyText: root.controller.tracksMeasured === 0
        ? "No track here has both cue points and a beat grid."
        : root.playlistName.length > 0 ? "Every cue point in this playlist is on its beat, or far from one."
        : "Every cue point is on its beat, or far from one."

    // The rows shown that can be ticked: not held back (sameOffset is the
    // model's word for held, whatever the reason).
    function firstTickableRow() {
        void root.controller.tickableCount;
        for (let i = 0; i < alignList.count; ++i) {
            const t = root.controller.tracks.get(i);
            if (t && !t.sameOffset) {
                return i;
            }
        }
        return -1;
    }
    readonly property int shownTickableCount: {
        void root.controller.tickableCount;
        let count = 0;
        for (let i = 0; i < alignList.count; ++i) {
            const t = root.controller.tracks.get(i);
            if (t && !t.sameOffset) {
                ++count;
            }
        }
        return count;
    }
    // The rows that cannot be ticked, under their own heading at the end
    // of the list (#395), and how faint such a row is drawn.
    readonly property int heldRowCount: alignList.count - root.shownTickableCount
    readonly property real heldRowOpacity: 0.5
    // What the rows above the list have to fit in (#615): the page's
    // column, not a row's own width, which a row of one column keeps at its
    // contents'.
    readonly property real columnWidth: root.width - 2 * Theme.pageMargin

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
    // The focused row is framed for the keyboard only: a click puts the
    // focus on its row too, and is no reason to mark it.
    property bool focusByKeyboard: true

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

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { root.controller.scan(root.rekordboxPath, root.enginePath); }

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
        // In a narrow window (#615) the words go above the slider, which
        // shrinks before that.
        GridLayout {
            id: toleranceRow
            objectName: "toleranceRow"
            readonly property bool fits: root.columnWidth >= toleranceText.implicitWidth + Theme.scaled(140)
                + toleranceLabel.Layout.preferredWidth + 2 * columnSpacing
            Layout.fillWidth: true
            columns: fits ? 4 : 2
            columnSpacing: Theme.rowSpacing
            rowSpacing: 0
            Label {
                id: toleranceText
                textFormat: Text.PlainText
                Layout.columnSpan: toleranceRow.fits ? 1 : 2
                text: "Off the beat by up to"
                color: Theme.textMuted
            }
            Slider {
                id: toleranceSlider
                objectName: "toleranceSlider"
                Layout.fillWidth: true
                Layout.maximumWidth: Theme.scaled(260)
                Layout.minimumWidth: Theme.scaled(100)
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
                id: toleranceLabel
                textFormat: Text.PlainText
                objectName: "toleranceLabel"
                text: root.controller.toleranceMs + " ms"
                Layout.preferredWidth: Theme.scaled(56)
            }
            Item {
                visible: toleranceRow.fits
                Layout.fillWidth: true
            }
        }

        // The playlist picker goes below the count where both don't fit (#615).
        GridLayout {
            id: summaryRow
            objectName: "summaryRow"
            readonly property bool fits: root.columnWidth >= Theme.scaled(220) + playlistPicker.implicitWidth + columnSpacing
            Layout.fillWidth: true
            columns: fits ? 2 : 1
            columnSpacing: Theme.rowSpacing
            rowSpacing: Theme.tightSpacing
            visible: root.controller.checked
            Label {
                textFormat: Text.PlainText
                objectName: "alignSummary"
                readonly property int hiddenTicked: root.controller.hiddenTickedCount ?? 0
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.bold: true
                text: alignList.count === 0
                    ? "No cue point " + (root.playlistName.length > 0 ? "in \"" + root.playlistName + "\" " : "")
                      + "is off its beat by " + root.controller.toleranceMs + " ms or less."
                      + (hiddenTicked > 0 ? " " + root.plural(hiddenTicked, "ticked track is", "ticked tracks are")
                         + " not shown." : "")
                    : root.plural(root.controller.cuePointCount, "cue point", "cue points") + " off the beat in "
                      + root.plural(alignList.count, "track", "tracks")
                      + (root.controller.tickedCount > 0 ? ", " + root.controller.tickedCount + " ticked" : "")
                      + (hiddenTicked > 0 ? " (" + hiddenTicked + " not shown)" : "")
            }
            PlaylistPickerCombo {
                id: playlistPicker
                objectName: "playlistPicker"
                visible: count > 1
                Layout.minimumWidth: 140
                enabled: !root.controller.busy && !root.controller.writing
                model: root.playlistPickerModel
                currentIndex: {
                    const at = (root.controller.playlistNames ?? []).indexOf(root.playlistName);
                    return at < 0 ? 0 : at + 1;
                }
                ToolTip.visible: hovered
                ToolTip.text: "Show the tracks of one playlist. Align still moves everything ticked, shown or not."
                onPlaylistPicked: (index, modelData) => {
                    root.controller.playlistName = index === 0 ? "" : modelData.name;
                }
            }
        }

        // What the last Align save did (#394), clean or not: gone with the
        // next tick, tolerance or playlist chosen.
        Label {
            textFormat: Text.PlainText
            objectName: "alignSaveReport"
            Layout.fillWidth: true
            visible: root.controller.checked && text.length > 0
            wrapMode: Text.WordWrap
            color: Theme.good
            text: root.controller.saveReport ?? ""
        }

        // Select All and Select None: every track, shown or not, that can
        // be ticked. Alike, and greyed, with alignNothingTickable below
        // saying why, while no row shown can be ticked.
        // Expand All, then Select All and None on a line of their own where
        // the three don't fit (#615).
        GridLayout {
            id: selectRow
            objectName: "selectRow"
            readonly property bool fits: root.columnWidth >= expandAllButton.implicitWidth + selectButtons.implicitWidth
                + Theme.scaled(24)
            Layout.fillWidth: true
            columns: fits ? 3 : 1
            columnSpacing: Theme.tightSpacing
            rowSpacing: Theme.tightSpacing
            visible: root.controller.checked && (alignList.count > 0 || root.playlistName.length > 0)
            Button {
                id: expandAllButton
                objectName: "expandAllButton"
                flat: true
                text: root.allExpanded ? "Collapse All" : "Expand All"
                enabled: alignList.count > 0
                onClicked: root.expandAll(!root.allExpanded)
            }
            Item {
                visible: selectRow.fits
                Layout.fillWidth: true
            }
            RowLayout {
                id: selectButtons
                objectName: "selectButtons"
                spacing: Theme.tightSpacing
                Button {
                    objectName: "selectAllButton"
                    text: "Select All"
                    flat: false
                    enabled: !root.controller.busy && !root.controller.writing && root.shownTickableCount > 0
                        && root.controller.tickedCount < root.controller.tickableCount
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: "Tick every track that can be aligned, in every playlist. Align moves their cue points "
                        + "onto the nearest beats, backed up first."
                    onClicked: root.controller.tickAll(true)
                }
                Button {
                    objectName: "selectNoneButton"
                    text: "Select None"
                    flat: false
                    enabled: !root.controller.busy && !root.controller.writing && root.controller.stagedCount > 0
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: "Untick every track. Nothing was written."
                    onClicked: root.controller.tickAll(false)
                }
            }
        }

        // Every row shown is one Align leaves alone: its tick is greyed and
        // Select All has nothing to take, so the page says why and what
        // does put it right.
        Label {
            textFormat: Text.PlainText
            objectName: "alignNothingTickable"
            Layout.fillWidth: true
            visible: root.controller.checked && !root.controller.busy && text.length > 0
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: {
                const count = alignList.count;
                if (count === 0 || root.shownTickableCount > 0) {
                    return "";
                }
                let library = 0;
                for (let i = 0; i < count; ++i) {
                    const t = root.controller.tracks.get(i);
                    if (t && t.libraryOffset) {
                        ++library;
                    }
                }
                const opening = count === 1 ? "This track cannot be ticked: " : "None of these tracks can be ticked: ";
                if (library === count) {
                    return opening + (count === 1 ? "its cue points are" : "their cue points are")
                        + " off by exactly what the MP3 sits apart in " + FormatLabels.rekordbox + " and in "
                        + FormatLabels.engineDj + ". Sync Cue Points puts that right; moving them to the nearest beat "
                        + "would not.";
                }
                if (library === 0) {
                    return opening + (count === 1 ? "its cue points are" : "each one's cue points are")
                        + " all off by the same amount, so the beat grid is more likely shifted than the cue points "
                        + "misplaced. Analyse the track again, or copy " + FormatLabels.rekordbox + "'s beat grid in "
                        + "Beat Grids & Waveforms.";
                }
                return opening + "some are off by the MP3's offset between " + FormatLabels.rekordbox + " and "
                    + FormatLabels.engineDj + ", which Sync Cue Points puts right, and the others have every cue point "
                    + "off by the same amount, which points at a shifted beat grid. Each row says which, on a line of its own.";
            }
        }

        Label {
            textFormat: Text.PlainText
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
            bottomMargin: 80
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

            // The rows that cannot be ticked come last (the controller
            // sorts them there), under a heading of their own (#395).
            section.property: "sameOffset"
            section.criteria: ViewSection.FullString
            section.delegate: Item {
                id: heldHeading
                required property string section
                readonly property bool held: section === "true"
                objectName: held ? "heldHeading" : "tickableHeading"
                // A section delegate has no ListView.view of its own.
                width: alignList.width
                height: held ? (alignList.count > root.heldRowCount ? Theme.sectionSpacing : 0)
                               + heldHeadingRow.implicitHeight + Theme.tightSpacing : 0
                visible: held
                RowLayout {
                    id: heldHeadingRow
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Theme.tightSpacing
                    spacing: Theme.rowSpacing
                    Subtitle {
                        objectName: "heldHeadingText"
                        Layout.alignment: Qt.AlignBaseline
                        text: "Can't be aligned"
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "heldHeadingCount"
                        Layout.alignment: Qt.AlignBaseline
                        text: root.heldRowCount
                        font.family: Theme.dataFamily
                        color: Theme.textMuted
                    }
                    Item { Layout.fillWidth: true }
                }
            }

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
                required property bool changedSinceChosen
                readonly property bool expanded: root.isExpanded(key)
                // Held back (#395): the whole row looks disabled, not only
                // its tick; it still opens, and its tick still says why.
                readonly property real heldOpacity: sameOffset ? root.heldRowOpacity : 1
                objectName: "alignRow_" + key
                width: ListView.view ? ListView.view.width : 0
                height: rowColumn.implicitHeight + 2 * Theme.tightSpacing
                radius: Theme.cornerRadius
                color: rowHover.hovered || alignRow.expanded ? Theme.rowHover : Theme.surface
                border.width: alignRow.activeFocus && root.focusByKeyboard ? 2 : 0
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
                    root.focusByKeyboard = true;
                    if (event.key === Qt.Key_Space) {
                        root.setExpanded(alignRow.key, !alignRow.expanded);
                    } else if (event.key === Qt.Key_Right) {
                        root.setExpanded(alignRow.key, true);
                    } else if (event.key === Qt.Key_Left) {
                        root.setExpanded(alignRow.key, false);
                    } else if (event.key === Qt.Key_Down) {
                        root.focusRow(alignRow.index + 1);
                    } else if (event.key === Qt.Key_Up) {
                        root.focusRow(alignRow.index - 1);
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
                        // A greyed tick takes no click, and it falls
                        // through to here: it is the tick's, not the
                        // row's, and opens nothing (#393).
                        const onTick = mapToItem(rowTickBox, mouse.x, mouse.y);
                        if (rowTickBox.contains(onTick)) {
                            return;
                        }
                        root.focusByKeyboard = false;
                        alignRow.forceActiveFocus();
                        root.setExpanded(alignRow.key, !alignRow.expanded);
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

                        // The tick in an item of its own: a disabled tick
                        // takes no hover, and a held row's tick still says
                        // why it is greyed (#395).
                        Item {
                            objectName: "rowTickHoverZone"
                            implicitWidth: rowTickBox.implicitWidth
                            implicitHeight: rowTickBox.implicitHeight
                            readonly property bool showsReason: rowTickHover.hovered
                            readonly property string reason: alignRow.libraryOffset
                                ? "Off by exactly what this MP3 sits apart in rekordbox and in Engine: one library holds "
                                  + "the other's number. Sync Cue Points puts that right; the nearest beat would not."
                                : alignRow.sameOffset
                                ? "Every cue point of this track is off by the same amount: its beat grid is more likely "
                                  + "shifted than its cue points misplaced, so they are not moved."
                                : alignRow.staged ? "Staged: press Align to write it. Untick to take it back."
                                : "Tick to stage moving the cue points listed here onto their nearest beats."
                            HoverHandler { id: rowTickHover }
                            ToolTip.visible: showsReason
                            ToolTip.delay: 400
                            ToolTip.text: reason
                        SeabassCheckBox {
                            id: rowTickBox
                            anchors.fill: parent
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
                            onToggled: {
                                root.controller.setTicked(alignRow.index, checked);
                                checked = Qt.binding(() => alignRow.ticked);
                            }
                        }
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Theme.tightSpacing
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "rowTitle"
                                    opacity: alignRow.heldOpacity
                                    text: alignRow.title
                                    elide: Text.ElideRight
                                    Layout.maximumWidth: implicitWidth
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                }
                                StatusBadge {
                                    objectName: "rowState"
                                    opacity: alignRow.heldOpacity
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
                                textFormat: Text.PlainText
                                objectName: "rowDetail"
                                opacity: alignRow.heldOpacity
                                Layout.fillWidth: true
                                text: alignRow.artist.length > 0 ? alignRow.artist + ": " + alignRow.detail : alignRow.detail
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                elide: Text.ElideRight
                            }
                            ChangedSinceChosenNote {
                                Layout.fillWidth: true
                                visible: alignRow.changedSinceChosen
                            }
                            // Held back: why the tick is greyed, on the
                            // row itself (#393), as its tooltip says.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "rowHeldReason"
                                Layout.fillWidth: true
                                visible: alignRow.sameOffset
                                text: !alignRow.sameOffset ? ""
                                    : alignRow.libraryOffset
                                    ? "Can't be ticked: off by exactly what this MP3 sits apart in "
                                      + FormatLabels.rekordbox + " and in " + FormatLabels.engineDj
                                      + ". Sync Cue Points puts that right."
                                    : "Can't be ticked: every cue point is off by the same amount, so the beat grid "
                                      + "is more likely shifted. Analyse the track again, or copy "
                                      + FormatLabels.rekordbox + "'s beat grid."
                                color: Theme.warnText
                                font.pointSize: Theme.fontSmall
                                wrapMode: Text.WordWrap
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowFormat"
                            opacity: alignRow.heldOpacity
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
                        // Of the row, not of its own width: that comes while it
                        // is laid out, and columns that change then are not
                        // laid out again (#616).
                        columns: rowColumn.width - Layout.leftMargin >= 2 * Theme.scaled(360) + Theme.rowSpacing ? 2 : 1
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
                                onBackRequested: {
                                    root.focusByKeyboard = true;
                                    alignRow.forceActiveFocus();
                                }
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
                text: root.emptyText
                detail: root.controller.tracksMeasured === 0 ? ""
                    : root.playlistName.length > 0 ? "Only \"" + root.playlistName + "\" is shown. "
                      + "Choose All tracks to see the rest."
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
