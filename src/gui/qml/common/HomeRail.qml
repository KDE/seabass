// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "HomeModel.js" as HomeModel

// The home screen's rail: which stick, and which kind of tool. Two
// sections, "USB Sticks" (one line per row of the stick model) and "Tools"
// (Explore, Sync, Backup, Maintain), down the left of the page, or, in
// a narrow window (compact), a grid of chips above the pane: two columns
// when two of the widest chip fit side by side, one below that.
//
// It shows the selection and reports clicks; it does not keep the
// selection itself. The page owns selectedStickKey and selectedGroup and
// sets them in answer to stickActivated and groupActivated, so the rules
// for what gets selected (on load, on arrival, on removal, remembered
// across runs) live in one place, and nothing here breaks a binding the
// page made.
//
// Every entry's text starts one pill padding in from the rail's left
// edge, the section labels' included, so the rail has one text line of
// its own; the pills themselves sit on the page's left line.
FocusScope {
    id: root
    objectName: "homeRail"

    // The stick model: MediaController's DetectedStickListModel, or a
    // plain array of stick objects in the tests. Rows carry label,
    // mountPoint, devicePath, isSdCard and isFolder at least.
    required property var sticks
    // mountPoint when non-empty, else devicePath: the same key the
    // page's stick rows are named by (stickRow:<key>).
    property string selectedStickKey: ""
    // "explore", "sync", "backup" or "maintain".
    property string selectedGroup: "explore"
    // Just a music player (HomeModel.homeShows): no sticks and no tools.
    property bool justPlayer: false
    readonly property var shows: HomeModel.homeShows(root.justPlayer)
    // A narrow window: a grid of chips rather than a column.
    property bool compact: false
    // The chip grid's columns: two when two chips as wide as the widest
    // (a stick's label or a group's name, with its icon and padding) fit
    // side by side, else one. Always one in the column form.
    readonly property real widestChip: {
        let widest = 0;
        for (let i = 0; i < stickRepeater.count; ++i) {
            const item = stickRepeater.itemAt(i);
            if (item) {
                widest = Math.max(widest, item.implicitWidth);
            }
        }
        for (let i = 0; i < groupRepeater.count; ++i) {
            const item = groupRepeater.itemAt(i);
            if (item) {
                widest = Math.max(widest, item.implicitWidth);
            }
        }
        return widest;
    }
    readonly property int chipColumns: root.compact && root.width >= 2 * root.widestChip + Theme.tightSpacing ? 2 : 1
    // Every chip's width: its column's, whole pixels, so two of them and
    // the gap between never add up to a hair more than the row.
    readonly property real chipWidth: Math.floor((root.width - (root.chipColumns - 1) * Theme.tightSpacing)
                                                 / root.chipColumns)

    signal stickActivated(string key)
    // The small eject glyph a mounted stick's row shows under the pointer.
    signal stickEjectRequested(string devicePath)
    signal groupActivated(string group)
    // One of the entries for this computer: a thing to do, not a group to
    // select, so it is never drawn as selected.
    signal computerActivated(string key)
    // The cross of one of `musicEntries`.
    signal computerCloseRequested(string key)
    // The folders with music and the dropped music that are open
    // (HomeModel.musicEntries): above this computer's own entries.
    property var musicEntries: []

    // The tool groups, shared with the page (HomeModel.js).
    readonly property var groups: HomeModel.groups().filter((group) => root.shows.groups.indexOf(group.key) >= 0)
    readonly property var computerEntries: root.musicEntries.concat(
        HomeModel.computerEntries().filter((entry) => root.shows.computer.indexOf(entry.key) >= 0))

    implicitWidth: Theme.homeRailWidth
    implicitHeight: flow.implicitHeight

    // ---- the model, whichever shape it comes in ---------------------
    //
    // The Repeater below copes with an array and a model on its own;
    // HomeModel reads rows directly for what needs them, the same way
    // the page does.
    function hasKey(key) {
        const count = HomeModel.rowCount(root.sticks);
        for (let i = 0; i < count; ++i) {
            if (HomeModel.keyOf(HomeModel.rowAt(root.sticks, i)) === key) {
                return true;
            }
        }
        return false;
    }
    function groupIndex(key) {
        for (let i = 0; i < root.groups.length; ++i) {
            if (root.groups[i].key === key) {
                return i;
            }
        }
        return -1;
    }
    function stickIndex(key) {
        for (let i = 0; i < stickRepeater.count; ++i) {
            const item = stickRepeater.itemAt(i);
            if (item && item.key === key) {
                return i;
            }
        }
        return -1;
    }

    // ---- arrivals ---------------------------------------------------
    //
    // A stick arriving is animated in, the way the stick list did it: a
    // fade and a small overshooting grow. "Arriving" means a key this
    // rail has not shown before, not a delegate being created: the rows
    // present when the rail is built do not bounce, and a model that
    // replaces itself wholesale (a plain array reassigned) rebuilds its
    // delegates without every stick looking new.
    //
    // A stick goes by two keys over its life, its device path until it
    // is mounted and its mount point after, and each row remembers every
    // key it has had (ownKeys), so a stick that leaves is forgotten under
    // all of them: plugged in again, under either, it arrives again.
    //
    // A Set, not a plain object's names: a name deleted and given again,
    // over and over as sticks come and go, runs into a Qt 6.11.1 bug
    // (QTBUG-147153) that writes past the object's end once its class has
    // seen 255 such changes.
    property bool ready: false
    property var seenKeys: new Set()
    function noteKey(key, entry) {
        const isNew = root.ready && key.length > 0 && !root.seenKeys.has(key);
        root.seenKeys.add(key);
        if (key.length > 0 && entry.ownKeys.indexOf(key) < 0) {
            entry.ownKeys.push(key);
        }
        return isNew;
    }
    Component.onCompleted: root.ready = true

    // The other rows slide to make room, or to close the gap, only while
    // a stick is coming or going. Any other relayout (the window resized,
    // the compact form switched on) is the rail being redrawn, not
    // something moving, and animating it would only make it lag.
    property bool sticksMoving: false
    function noteMovement() {
        root.sticksMoving = true;
        settle.restart();
    }
    Timer {
        id: settle
        interval: Theme.arrivalTransitionDuration
        onTriggered: root.sticksMoving = false
    }

    // Brings an entry the keyboard came to into view, where the rail is taller
    // than its room; the first one with its section's label above it.
    function show(entry) {
        const top = entry === stickRepeater.itemAt(0) ? 0 : entry.y;
        const lowest = Math.max(0, view.contentHeight - view.height);
        view.contentY = Math.max(0, Math.min(lowest, top, Math.max(view.contentY, entry.y + entry.height - view.height)));
    }

    function showStick(key) {
        flow.forceLayout();
        const index = root.stickIndex(key);
        if (index >= 0) {
            root.show(stickRepeater.itemAt(index));
        }
    }

    // As tall as its entries, or as the room it is given: it scrolls then, so
    // that every entry can be reached in a low window.
    Flickable {
        id: view
        objectName: "homeRailView"
        anchors.fill: parent
        contentWidth: width
        contentHeight: flow.implicitHeight
        // Not for a fraction of a pixel that a layout rounded away. Clipped
        // only then: a stick that arrives grows past the edge for a moment.
        interactive: contentHeight > height + 1
        clip: interactive
        boundsBehavior: Flickable.StopAtBounds
        // A stick comes or goes right after a turn of the wheel, before the
        // rail has moved: Flickable drops that turn but stays `moving` for
        // good, with its scroll bar shown, and the next click only ends that
        // (#601). A rail that has moved comes to rest by itself.
        property real movingFrom: 0
        onMovingChanged: {
            if (view.moving) {
                view.movingFrom = view.contentY;
            }
        }
        onContentHeightChanged: {
            if (view.moving && view.contentY === view.movingFrom) {
                view.cancelFlick();
            }
        }
        ScrollBar.vertical: ScrollBar {
            policy: view.interactive ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
        }

        Flow {
            id: flow
            width: view.width
            spacing: root.compact ? Theme.tightSpacing : 0

            // The rows below the one that went (or above the one that came)
            // slide into place rather than jump, softer than the arrival
            // itself so the eye stays on the stick.
            move: root.sticksMoving ? slide : null
            Transition {
                id: slide
                NumberAnimation {
                    properties: "x,y"
                    duration: Theme.arrivalTransitionDuration
                    easing.type: Easing.OutQuint
                }
            }

            TableHeaderLabel {
                objectName: "railSticksLabel"
                visible: root.shows.sticks
                label: "USB Sticks"
                width: flow.width
                leftPadding: Theme.crumbTextInset
                bottomPadding: Theme.tightSpacing
            }

            Repeater {
                id: stickRepeater
                model: root.shows.sticks && root.sticks !== null && root.sticks !== undefined ? root.sticks : []

                delegate: RailEntry {
                    id: stickEntry
                    required property int index
                    required property string label
                    required property string mountPoint
                    required property string devicePath
                    required property bool isSdCard
                    required property bool isFolder
                    // The row itself, for a role a model may not carry
                    // (`mounted`): asked for by name, a missing one is false.
                    required property var model
                    readonly property string key: mountPoint.length > 0 ? mountPoint : devicePath
                    // Every key this row has gone by (see noteKey).
                    property var ownKeys: []

                    objectName: "railStick:" + key
                    isStick: true
                    compact: root.compact
                    columnWidth: root.compact ? root.chipWidth : flow.width
                    text: label
                    stickIsSdCard: isSdCard
                    stickIsFolder: isFolder
                    ejectable: model.mounted === true && !isFolder && !root.compact
                    onEjectRequested: root.stickEjectRequested(devicePath)
                    fontSize: Theme.fontSmall
                    verticalPadding: Theme.tightSpacing
                    selected: key === root.selectedStickKey
                    hasCursor: stickKeys.activeFocus && stickKeys.cursor === index
                    onCursorArrived: root.show(stickEntry)
                    onActivated: root.stickActivated(stickEntry.key)

                    Component.onCompleted: {
                        if (root.noteKey(key, stickEntry)) {
                            // Set before the first frame, not on the
                            // animation's first tick: otherwise the row is
                            // drawn once at full size before it arrives.
                            stickEntry.opacity = 0;
                            stickEntry.scale = 0.85;
                            root.noteMovement();
                            arrival.start();
                        }
                        stickEntry.created = true;
                    }
                    // Mounting turns the device key into the mount point:
                    // the same stick, not a new one. Only once created: the
                    // key's first value arrives as a change too, and noting
                    // it then would make every new stick look seen already.
                    property bool created: false
                    onKeyChanged: {
                        if (stickEntry.created) {
                            root.noteKey(key, stickEntry);
                        }
                    }

                    ParallelAnimation {
                        id: arrival
                        NumberAnimation {
                            target: stickEntry; property: "opacity"; from: 0; to: 1
                            duration: Theme.arrivalTransitionDuration; easing.type: Easing.OutCubic
                        }
                        NumberAnimation {
                            target: stickEntry; property: "scale"; from: 0.85; to: 1
                            duration: Theme.arrivalTransitionDuration
                            easing.type: Easing.OutBack; easing.overshoot: 1.8
                        }
                    }
                }

                // A stick leaving shrinks away rather than vanishing: a stand-in
                // with its look takes its place and animates out, since the
                // Repeater destroys the real one straight away.
                onItemRemoved: (index, item) => {
                    if (!root.ready || root.hasKey(item.key)) {
                        return;
                    }
                    for (let i = 0; i < item.ownKeys.length; ++i) {
                        root.seenKeys.delete(item.ownKeys[i]);
                    }
                    root.noteMovement();
                    ghostComponent.createObject(ghostLayer, {
                        objectName: "railStickLeaving:" + item.key,
                        x: item.x, y: item.y, width: item.width, height: item.height,
                        text: item.text, stickIsSdCard: item.stickIsSdCard, stickIsFolder: item.stickIsFolder,
                        selected: item.selected,
                    });
                }
            }

            Label {
                textFormat: Text.PlainText
                objectName: "railNoSticks"
                visible: root.shows.sticks && stickRepeater.count === 0
                // Its own width in the compact form (undefined resets it to
                // the text's); binding it to implicitWidth instead loops, as
                // an elided Text re-measures itself when its width is set.
                width: root.compact ? undefined : flow.width
                text: "No USB sticks detected"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                leftPadding: Theme.crumbTextInset
                rightPadding: Theme.crumbTextInset
                topPadding: Theme.tightSpacing
                bottomPadding: Theme.tightSpacing
                elide: Text.ElideRight
            }

            TableHeaderLabel {
                objectName: "railToolsLabel"
                visible: root.groups.length > 0
                label: "Tools"
                width: flow.width
                leftPadding: Theme.crumbTextInset
                topPadding: Theme.sectionSpacing
                bottomPadding: Theme.tightSpacing
            }

            Repeater {
                id: groupRepeater
                model: root.groups

                delegate: RailEntry {
                    id: groupEntry
                    required property int index
                    required property var modelData
                    objectName: "railGroup:" + modelData.key
                    compact: root.compact
                    columnWidth: root.compact ? root.chipWidth : flow.width
                    text: modelData.name
                    iconName: modelData.icon
                    fontSize: Theme.fontNormal
                    verticalPadding: Theme.crumbTextInset
                    selected: modelData.key === root.selectedGroup
                    hasCursor: toolKeys.activeFocus && toolKeys.cursor === index
                    onCursorArrived: root.show(groupEntry)
                    onActivated: root.groupActivated(groupEntry.modelData.key)
                }
            }

            TableHeaderLabel {
                objectName: "railComputerLabel"
                label: "This computer"
                width: flow.width
                leftPadding: Theme.crumbTextInset
                topPadding: root.shows.sticks ? Theme.sectionSpacing : 0
                bottomPadding: Theme.tightSpacing
            }

            Repeater {
                id: computerRepeater
                model: root.computerEntries

                delegate: RailEntry {
                    id: computerEntry
                    required property int index
                    required property var modelData
                    objectName: "railComputer:" + modelData.key
                    compact: root.compact
                    // Alone on its line, so a chip may be wider than its column
                    // rather than cut its name; it does not count for
                    // widestChip either, or it would cost the others their
                    // second column.
                    columnWidth: root.compact
                        ? Math.min(flow.width, Math.max(root.chipWidth, Math.ceil(computerEntry.implicitWidth)))
                        : flow.width
                    text: modelData.name
                    iconName: modelData.icon
                    // The sticks' size: at the tools' the name is a hair too
                    // long for the column.
                    fontSize: Theme.fontSmall
                    // The open ones stand as close as the sticks do; chips
                    // beside each other are all as high.
                    verticalPadding: closable && !root.compact ? Theme.tightSpacing : Theme.crumbTextInset
                    faded: modelData.there === false
                    tip: modelData.tip ?? ""
                    closeText: modelData.closeText ?? ""
                    onCloseRequested: root.computerCloseRequested(computerEntry.modelData.key)
                    closeHasCursor: computerCloseKey.activeFocus && computerKeys.cursor === index
                    hasCursor: computerKeys.activeFocus && computerKeys.cursor === index
                    onCursorArrived: root.show(computerEntry)
                    onActivated: root.computerActivated(computerEntry.modelData.key)
                }
            }
        }

        // Above the flow, at its origin, so a stand-in lands exactly where the
        // row it replaces was drawn.
        Item {
            id: ghostLayer
            x: flow.x
            y: flow.y
            width: flow.width
            height: flow.height
        }
    }

    Component {
        id: ghostComponent
        RailEntry {
            id: ghost
            isStick: true
            interactive: false
            compact: root.compact
            fontSize: Theme.fontSmall
            verticalPadding: Theme.tightSpacing
            ParallelAnimation {
                running: true
                NumberAnimation {
                    target: ghost; property: "opacity"; to: 0
                    duration: Theme.departureTransitionDuration; easing.type: Easing.InCubic
                }
                NumberAnimation {
                    target: ghost; property: "scale"; to: 0.82
                    duration: Theme.departureTransitionDuration
                    easing.type: Easing.InBack; easing.overshoot: 1.4
                }
                onFinished: ghost.destroy()
            }
        }
    }

    // ---- keyboard ---------------------------------------------------
    //
    // Each section is one tab stop: Tab reaches the sticks, then the
    // tools, then this computer's, then whatever follows the rail (the
    // cards). Up and Down move a cursor a row within the focused section, and Enter or Space
    // activates the entry under it, exactly as a click would. In the
    // chip grid, Left and Right move between the columns of a row. The
    // cursor starts on the selected entry.
    component SectionKeys: Item {
        id: keys
        property int cursor: 0
        property int count: 0
        // The chip grid's columns (one in the column form).
        property int columns: 1
        signal activate(int index)
        signal focusEntered()
        onActiveFocusChanged: {
            if (activeFocus) {
                keys.focusEntered();
            }
        }
        onCountChanged: keys.cursor = Math.max(0, Math.min(keys.cursor, keys.count - 1))
        Keys.onPressed: (event) => {
            const columns = Math.max(1, keys.columns);
            const row = Math.floor(keys.cursor / columns);
            const lastRow = Math.floor((keys.count - 1) / columns);
            const column = keys.cursor % columns;
            if (event.key === Qt.Key_Up) {
                if (row > 0) {
                    keys.cursor -= columns;
                }
                event.accepted = true;
            } else if (event.key === Qt.Key_Down) {
                // Into the row below, or onto its last entry when that row
                // is shorter than this one.
                if (row < lastRow) {
                    keys.cursor = Math.min(keys.count - 1, keys.cursor + columns);
                }
                event.accepted = true;
            } else if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
                if (columns > 1) {
                    if (event.key === Qt.Key_Left && column > 0) {
                        keys.cursor -= 1;
                    } else if (event.key === Qt.Key_Right && column < columns - 1 && keys.cursor + 1 < keys.count) {
                        keys.cursor += 1;
                    }
                    event.accepted = true;
                }
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter
                       || event.key === Qt.Key_Space) {
                if (keys.count > 0) {
                    keys.activate(keys.cursor);
                }
                event.accepted = true;
            }
        }
    }

    SectionKeys {
        id: stickKeys
        objectName: "railStickKeys"
        activeFocusOnTab: stickRepeater.count > 0
        columns: root.chipColumns
        count: stickRepeater.count
        onFocusEntered: cursor = Math.max(0, root.stickIndex(root.selectedStickKey))
        onActivate: (index) => {
            const item = stickRepeater.itemAt(index);
            if (item) {
                root.stickActivated(item.key);
            }
        }
    }

    SectionKeys {
        id: toolKeys
        objectName: "railToolKeys"
        activeFocusOnTab: root.groups.length > 0
        columns: root.chipColumns
        count: root.groups.length
        onFocusEntered: cursor = Math.max(0, root.groupIndex(root.selectedGroup))
        onActivate: (index) => root.groupActivated(root.groups[index].key)
    }

    SectionKeys {
        id: computerKeys
        objectName: "railComputerKeys"
        activeFocusOnTab: root.computerEntries.length > 0
        count: root.computerEntries.length
        onActivate: (index) => root.computerActivated(root.computerEntries[index].key)
    }

    // The next tab stop after the entry the cursor is on: its cross.
    Item {
        id: computerCloseKey
        objectName: "railComputerCloseKey"
        readonly property var entry: root.computerEntries[computerKeys.cursor] ?? null
        readonly property string closeText: computerCloseKey.entry?.closeText ?? ""
        activeFocusOnTab: computerCloseKey.closeText.length > 0
        function close() {
            const key = computerCloseKey.entry.key;
            // First: the entry, and with it this stop, may be gone after.
            computerKeys.forceActiveFocus();
            root.computerCloseRequested(key);
        }
        Accessible.role: Accessible.Button
        Accessible.name: computerCloseKey.closeText.length > 0
            ? computerCloseKey.closeText + ": " + computerCloseKey.entry.name : ""
        Accessible.focusable: computerCloseKey.activeFocusOnTab
        Accessible.onPressAction: computerCloseKey.close()
        Keys.onReturnPressed: computerCloseKey.close()
        Keys.onEnterPressed: computerCloseKey.close()
        Keys.onSpacePressed: computerCloseKey.close()
    }

    // ---- one entry --------------------------------------------------
    //
    // A pill, full width in the column and as wide as its grid column in
    // the compact form, its icon and text on the left either way. Selected: the group background, full-strength
    // DemiBold text, the accent bar at its left edge and an accent icon,
    // stick and tool alike (the stick used to get only the pill, and read
    // as less selected than the tool beside it; Sebastian, 2026-09-28).
    // The rest are muted and shade on hover. Preferences' categories are
    // entries too (PreferencesCategoryList), without an icon.
    component RailEntry: Item {
        id: entry
        property string text
        property bool isStick: false
        property bool stickIsSdCard: false
        property bool stickIsFolder: false
        property string iconName: ""
        property bool selected: false
        property bool hasCursor: false
        property bool interactive: true
        property real fontSize: Theme.fontNormal
        property real verticalPadding: Theme.tightSpacing
        // An inline component sees none of this file's ids, so what it
        // needs from the rail is handed in.
        property bool compact: false
        property real columnWidth: 0
        // A stick that can be ejected from its row: see railEject.
        property bool ejectable: false
        // What its cross is called; an entry without one has no cross.
        property string closeText: ""
        readonly property bool closable: entry.closeText.length > 0
        property bool closeHasCursor: false
        // Listed, but not there right now.
        property bool faded: false
        property string tip: ""
        readonly property real glyphWidth: Math.round(name.fontInfo.pixelSize * 1.6)
        signal closeRequested()
        signal activated()
        signal ejectRequested()
        signal cursorArrived()
        onHasCursorChanged: {
            if (entry.hasCursor) {
                entry.cursorArrived();
            }
        }

        width: entry.columnWidth
        implicitWidth: content.implicitWidth + 2 * Theme.crumbTextInset + (entry.closable ? entry.glyphWidth : 0)
        implicitHeight: content.implicitHeight + 2 * entry.verticalPadding

        Accessible.role: Accessible.Button
        Accessible.name: entry.text
        Accessible.description: entry.tip
        Accessible.onPressAction: entry.activated()

        Rectangle {
            objectName: "railPill"
            anchors.fill: parent
            radius: Theme.cornerRadius
            color: entry.selected ? Theme.groupBackground
                : pointer.pressed ? Theme.rowPressed
                : pointer.containsMouse ? Theme.rowHover
                : "transparent"
            // Unselected chips need an edge to read as chips; in the
            // column the row itself is the shape.
            border.width: entry.compact && !entry.selected ? 1 : 0
            border.color: Theme.border
        }

        Rectangle {
            objectName: "railAccentBar"
            visible: entry.selected
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 3
            color: Theme.accent
        }

        RowLayout {
            id: content
            x: Theme.crumbTextInset
            opacity: entry.faded ? 0.5 : 1
            // Room kept for the eject glyph or the cross on every row that can show
            // it, hovered or not, so a name does not re-elide as the
            // pointer passes.
            width: entry.width - 2 * Theme.crumbTextInset - (entry.ejectable || entry.closable ? entry.glyphWidth : 0)
            anchors.verticalCenter: parent.verticalCenter
            spacing: entry.isStick ? Theme.tightSpacing : Theme.rowSpacing

            UsbStickIcon {
                objectName: "railIcon"
                visible: entry.isStick
                isSdCard: entry.stickIsSdCard
                isFolder: entry.stickIsFolder
                size: Math.round(name.fontInfo.pixelSize * 1.4)
                color: entry.selected ? Theme.accent : Theme.textMuted
                Layout.alignment: Qt.AlignVCenter
            }
            SeabassIcon {
                objectName: "railIcon"
                visible: !entry.isStick && entry.iconName.length > 0
                iconName: entry.iconName
                size: Math.round(name.fontInfo.pixelSize * 1.4)
                color: entry.selected ? Theme.accent : Theme.textMuted
                Layout.alignment: Qt.AlignVCenter
            }
            Label {
                textFormat: Text.PlainText
                id: name
                objectName: "railText"
                text: entry.text
                color: entry.selected ? Theme.text : Theme.textMuted
                font.pointSize: entry.fontSize
                font.weight: entry.selected ? Font.DemiBold : Font.Normal
                elide: Text.ElideRight
                // Whole pixels with one to spare, and no floor at the
                // natural width: a long label elides in the column, and a
                // short one is not abbreviated for a fraction of a pixel
                // (see the stick path label on StickListPage).
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.preferredWidth: Math.ceil(implicitWidth) + 1
                Layout.alignment: Qt.AlignVCenter
            }
        }

        // Where the keyboard cursor is, while its section has focus.
        Rectangle {
            objectName: "railCursor"
            anchors.fill: parent
            visible: entry.hasCursor
            radius: Theme.cornerRadius
            color: "transparent"
            border.width: 2
            border.color: Theme.accent
        }

        MouseArea {
            id: pointer
            anchors.fill: parent
            enabled: entry.interactive
            hoverEnabled: entry.interactive
            cursorShape: Qt.PointingHandCursor
            onClicked: entry.activated()
            ToolTip.visible: containsMouse && entry.tip.length > 0 && !closeArea.containsMouse
            ToolTip.text: entry.tip
        }

        // Eject, from the row: there only while the pointer is on the row,
        // so the rail stays a list of names. Above `pointer`, so a click on
        // it ejects and does not select.
        Item {
            id: railEject
            objectName: "railEject"
            visible: entry.ejectable && (pointer.containsMouse || ejectArea.containsMouse)
            anchors.right: parent.right
            anchors.rightMargin: Theme.tightSpacing
            anchors.verticalCenter: parent.verticalCenter
            width: entry.glyphWidth
            height: width
            SeabassIcon {
                anchors.centerIn: parent
                iconName: "media-eject"
                size: Math.round(name.fontInfo.pixelSize * 1.2)
                color: ejectArea.containsMouse ? Theme.text : Theme.textMuted
            }
            MouseArea {
                id: ejectArea
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: entry.ejectRequested()
                ToolTip.visible: containsMouse
                ToolTip.text: "Eject " + entry.text
            }
        }

        // Its cross, where a stick has its eject glyph; also while the
        // keyboard is on the entry or on the cross itself.
        Item {
            id: railClose
            objectName: "railClose"
            visible: entry.closable
                && (pointer.containsMouse || closeArea.containsMouse || entry.hasCursor || entry.closeHasCursor)
            anchors.right: parent.right
            anchors.rightMargin: Theme.tightSpacing
            anchors.verticalCenter: parent.verticalCenter
            width: entry.glyphWidth
            height: width
            Accessible.role: Accessible.Button
            Accessible.name: entry.closeText + ": " + entry.text
            Accessible.onPressAction: entry.closeRequested()
            SeabassIcon {
                anchors.centerIn: parent
                iconName: "window-close"
                size: Math.round(name.fontInfo.pixelSize * 1.2)
                color: closeArea.containsMouse || entry.closeHasCursor ? Theme.text : Theme.textMuted
            }
            Rectangle {
                objectName: "railCloseCursor"
                anchors.fill: parent
                visible: entry.closeHasCursor
                radius: Theme.cornerRadius
                color: "transparent"
                border.width: 2
                border.color: Theme.accent
            }
            MouseArea {
                id: closeArea
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: entry.closeRequested()
                ToolTip.visible: containsMouse || entry.closeHasCursor
                ToolTip.text: entry.closeText + " (nothing is deleted)"
            }
        }
    }
}
