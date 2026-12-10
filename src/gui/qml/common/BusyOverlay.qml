// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A big, centered "this is busy" overlay for a page's content area --
// used in place of the small progress bar that used to live tucked into
// the header's toolbar. Every action that drives `busy` on these pages
// already disables the header's own buttons while busy, so the rest of
// the page underneath is genuinely unusable for the duration anyway; a
// small corner indicator was easy to miss for exactly the state where the
// user is most likely to be waiting and wondering if anything's happening.
// Deliberately does not cover the header itself (only anchors.fill's the
// content area it's placed in) -- the header's own disabled-but-visible
// controls (search, format toggle, "Back") already communicate that
// state, and covering them too would hide the one thing (Back, if
// enabled) still meaningful mid-write.
Item {
    id: root
    required property bool busy
    property int current: 0
    property int total: 0
    property string label: "Working..."
    // A read-only scan can be stopped at any time (nothing to keep
    // consistent); the page then pops back to where the user came from.
    // Off for writes -- those are cancelled from WriteProgressDialog,
    // which stops at the next consistent point instead.
    property bool cancellable: false
    signal cancelRequested()

    // Passed straight through to ProgressReport. A caller that knows
    // more than "n of m" -- which phase it is in, which file it is on --
    // can now say so without the overlay needing to grow a second body.
    property var phases: []
    property string phase: ""
    property var phaseLabel: function(id) { return id; }
    property string unitName: ""
    property string currentItem: ""
    // Phases whose total is known; the bar sweeps in any other.
    property var determinatePhases: []
    property bool cancelEnabled: true
    // A quiet line under the report, for what the person should know while it runs.
    property string note: ""

    visible: root.busy
    z: 1000

    // Estimated-remaining-time support. Deliberately withheld for the
    // first 10 seconds -- an ETA computed from only a couple of ticks'
    // worth of progress is noise, not a useful number, and would just
    // flicker/jump around for the many scans that finish in a couple of
    // seconds anyway.
    property real _startTimeMs: 0
    property real _nowMs: 0
    readonly property real _elapsedSeconds: root.busy ? (root._nowMs - root._startTimeMs) / 1000 : 0
    readonly property string etaText: {
        if (root._elapsedSeconds < 10 || root.total <= 0 || root.current <= 0 || root.current >= root.total) {
            return "";
        }
        var rate = root.current / root._elapsedSeconds;
        if (rate <= 0) return "";
        var remainingSeconds = Math.max(0, (root.total - root.current) / rate);
        if (remainingSeconds < 60) {
            return "~" + Math.round(remainingSeconds) + "s remaining";
        }
        var minutes = Math.floor(remainingSeconds / 60);
        var seconds = Math.round(remainingSeconds % 60);
        return "~" + minutes + "m " + seconds + "s remaining";
    }

    onBusyChanged: {
        if (root.busy) {
            root.movedByHand = false;
            root._startTimeMs = Date.now();
            root._nowMs = root._startTimeMs;
            etaTimer.restart();
            root.focusBeforeText = root.Window.activeFocusItem;
            root.textHoldsFocus = false;
        } else {
            etaTimer.stop();
            root.giveFocusBack();
        }
    }

    // --- The keyboard after the overlay ---
    //
    // The title and the report's texts take the focus when pressed, so
    // Ctrl+C copies what is selected. When the overlay stops being busy
    // with one of them holding the focus, the item that had it before is
    // given it back. Followed only while busy: hiding the overlay moves
    // the focus off its texts before or after onBusyChanged runs, and
    // that move is not one to follow.
    property Item focusBeforeText: null
    property bool textHoldsFocus: false
    function holdsInColumn(item) {
        for (let at = item; at; at = at.parent) {
            if (at === column) {
                return true;
            }
        }
        return false;
    }
    Connections {
        target: root.Window
        function onActiveFocusItemChanged() {
            const item = root.Window.activeFocusItem;
            if (!root.busy || !item) {
                return;
            }
            if (root.holdsInColumn(item)) {
                root.textHoldsFocus = item.readOnly === true;
            } else {
                root.focusBeforeText = item;
                root.textHoldsFocus = false;
            }
        }
    }
    function giveFocusBack() {
        if (!root.textHoldsFocus) {
            return;
        }
        root.textHoldsFocus = false;
        const item = root.focusBeforeText;
        if (item && item.visible) {
            item.forceActiveFocus();
        }
    }

    Timer {
        id: etaTimer
        interval: 1000
        repeat: true
        onTriggered: root._nowMs = Date.now()
    }

    // Dims rather than fully hides -- makes clear the same content is
    // still there and will return, not that the page has been replaced.
    Rectangle {
        anchors.fill: parent
        color: Theme.background
        opacity: 0.72
    }

    // --- Where the column sits ---
    //
    // On the window's centre, not this overlay's: on a page with a tall
    // header the content area's centre is low in the window. Kept inside
    // the overlay all the same. Dragging the scrim moves the column,
    // inside the overlay, until the next time the overlay turns busy,
    // which centres it again.
    property bool movedByHand: false
    property real movedX: 0
    property real movedY: 0
    // Where the window's centre is in this overlay's coordinates: the
    // window's middle less this overlay's position in the window, summed
    // over its ancestors so the binding follows the overlay as anything
    // above it moves (a header growing, a page sliding in). Scale and
    // rotation are not taken into account; no page applies either.
    readonly property point windowCentre: {
        const window = root.Window.window;
        if (!window) {
            return Qt.point(root.width / 2, root.height / 2);
        }
        let left = 0;
        let top = 0;
        for (let item = root; item; item = item.parent) {
            left += item.x;
            top += item.y;
        }
        return Qt.point(window.width / 2 - left, window.height / 2 - top);
    }
    function placeWithin(value, size, room) {
        return Math.max(Math.min(0, room - size), Math.min(value, Math.max(0, room - size)));
    }

    MouseArea {
        // Absorbs clicks/hover so nothing scrollable/clickable underneath
        // reacts while this is up, even for controls that don't otherwise
        // bind their own `enabled` to busy. A drag on it moves the column.
        id: scrimArea
        objectName: "busyOverlayScrim"
        anchors.fill: parent
        hoverEnabled: true
        preventStealing: true
        property point pressedAt: Qt.point(0, 0)
        property point columnAt: Qt.point(0, 0)
        property bool dragging: false
        onPressed: (mouse) => {
            scrimArea.pressedAt = Qt.point(mouse.x, mouse.y);
            scrimArea.columnAt = Qt.point(column.x, column.y);
            scrimArea.dragging = false;
        }
        onPositionChanged: (mouse) => {
            if (!scrimArea.pressed) {
                return;
            }
            const dx = mouse.x - scrimArea.pressedAt.x;
            const dy = mouse.y - scrimArea.pressedAt.y;
            if (!scrimArea.dragging
                    && Math.abs(dx) < Qt.styleHints.startDragDistance
                    && Math.abs(dy) < Qt.styleHints.startDragDistance) {
                return;
            }
            scrimArea.dragging = true;
            root.movedX = scrimArea.columnAt.x + dx;
            root.movedY = scrimArea.columnAt.y + dy;
            root.movedByHand = true;
        }
        onClicked: {}
    }

    // The body is ProgressReport, so this overlay and the inline
    // progress on the backup/clone/restore pages are the same thing
    // drawn in the same way -- the bar, the counts, the ETA and the
    // Cancel button all come from one component now rather than three
    // copies that had drifted into three slightly different bars.
    //
    // The overlay's own job is what is left: dimming the page, holding
    // the label above the report, and placing it (see windowCentre).
    ColumnLayout {
        id: column
        objectName: "busyOverlayColumn"
        // `root` is null while a page tears the overlay down, and the
        // column's size changes on the way out.
        x: root ? Theme.snap(root.placeWithin(root.movedByHand ? root.movedX : root.windowCentre.x - column.width / 2,
                                              column.width, root.width)) : 0
        y: root ? Theme.snap(root.placeWithin(root.movedByHand ? root.movedY : root.windowCentre.y - column.height / 2,
                                              column.height, root.height)) : 0
        // The whole column, title too, is what a toast keeps clear of
        // (#122); the report inside it adds itself as well.
        Component.onCompleted: ProgressAreas.add(column)
        Component.onDestruction: ProgressAreas.remove(column)
        spacing: 12
        width: Math.min(parent.width - 64, 420)

        SelectableText {
            objectName: "busyOverlayTitle"
            Layout.alignment: Qt.AlignHCenter
            Layout.fillWidth: true
            horizontalAlignment: TextEdit.AlignHCenter
            wrapMode: TextEdit.WordWrap
            text: root.label
            color: Theme.text  // see PageTitle: not the style's palette
            font.bold: true
            font.pointSize: Theme.fontLarge
        }

        ProgressReport {
            objectName: "progressReport"
            Layout.fillWidth: true
            phases: root.phases
            phase: root.phase
            phaseLabel: root.phaseLabel
            unitsDone: root.current
            unitsTotal: root.total
            unitName: root.unitName
            currentItem: root.currentItem
            // The overlay computes its own ETA from elapsed time, since
            // most of its callers count items rather than bytes and have
            // no rate to report. Handed over as a formatted string so
            // ProgressReport does not need two ways to say the same
            // thing; see etaText above.
            etaSeconds: -1
            // Beside Cancel, on a line that is there from the first
            // moment, so the estimate coming in after ten seconds moves
            // nothing in this centred column (#118).
            remainingText: root.etaText
            reserveRemainingLine: true
            determinatePhases: root.determinatePhases
            cancellable: root.cancellable
            cancelEnabled: root.cancelEnabled
            onCancelRequested: root.cancelRequested()
        }

        SelectableText {
            objectName: "busyOverlayNote"
            Layout.fillWidth: true
            visible: root.note.length > 0
            horizontalAlignment: TextEdit.AlignHCenter
            wrapMode: TextEdit.WordWrap
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            text: root.note
        }
    }
}