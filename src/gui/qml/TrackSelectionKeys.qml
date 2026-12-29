// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick

// The keyboard of Browse's track list (#564): the arrow keys and their kin
// move the selection, with Shift they stretch it, Ctrl+A selects every row,
// Enter opens the details, the Menu key and Shift+F10 the row's menu, Escape
// deselects, Delete asks for the tracks to go. The
// selection itself is the model's (TrackListModel); this turns keys into it,
// keeps the view's current row on it and brings it into view.
//
// The view hands its keys over: Keys.onPressed: event => keys.press(event).
Item {
    id: root

    required property ListView list
    // The list's TrackListModel.
    required property var tracks
    // Escape is somebody else's now (an import it stops, a drag): it is
    // left alone, and goes on to the items the list is in.
    property bool escapeWanted: false
    // Rows are being dragged: Delete does nothing until they are let go.
    property bool dragging: false
    // The list is being read again: until that is over it holds the rows of
    // the read before, another library's perhaps. No key does anything.
    property bool busy: false
    // How long after the last key the details follow. Each track they show
    // is read on the window's thread, too much for every row a held key
    // passes.
    property int followDelay: 150

    // A Mac laptop's "delete" key sends Backspace, and has no other without
    // fn. A property for the tests.
    property bool backspaceDeletes: Qt.platform.os === "osx"

    // The details, where they are open, are to show the selected track.
    signal followRequested()
    signal detailsRequested(string sourceId)
    // The current row's menu; `row` is its item in the list.
    signal menuRequested(var row)
    // The Delete key on the selected rows.
    signal deleteRequested()

    visible: false

    // Where the keys go on from: kept when the row is deselected.
    function currentRow() {
        const id = root.tracks.currentSourceId;
        return id.length > 0 ? root.tracks.indexOfSourceId(id) : -1;
    }
    // The current row while it is selected, else -1: only that one is kept
    // in sight.
    function currentSelectedRow() {
        return root.tracks.isSelected(root.tracks.currentSourceId) ? root.currentRow() : -1;
    }

    // One row, by its number in the list, or (`stretch`) the rows from the
    // range's start to it. The keyboard leaves a button of the row it was on
    // first: that button is no Tab stop once another row is the current one.
    function selectRow(row, stretch) {
        if (root.list.activeFocus && root.list.currentItem !== null) {
            root.list.currentItem.forceActiveFocus();
        }
        if (stretch === true) {
            root.tracks.selectRangeTo(root.tracks.sourceIdAt(row), false);
        } else {
            root.tracks.selectOnly(root.tracks.sourceIdAt(row));
        }
    }

    // By a click: the details follow at once.
    function follow() {
        followTimer.stop();
        root.followRequested();
    }
    Timer {
        id: followTimer
        interval: root.followDelay
        onTriggered: root.followRequested()
    }

    // The view moves its current row's number along as rows come and go, but
    // a new list keeps the number and not the track. Again a moment later: a
    // view that has not taken the new list yet refuses a row past its old end.
    function syncCurrentIndex() {
        root.list.currentIndex = root.currentRow();
    }
    Connections {
        target: root.tracks
        function onModelReset() {
            root.syncCurrentIndex();
            Qt.callLater(root.syncCurrentIndex);
        }
        function onSelectionChanged() { root.syncCurrentIndex(); }
    }

    // The selected row is in sight whole or in part.
    function currentInView() {
        const row = root.currentSelectedRow();
        const item = row >= 0 ? root.list.itemAtIndex(row) : null;
        return item !== null && item.y + item.height > root.list.contentY && item.y < root.list.contentY + root.list.height;
    }
    // Clear of what lies over the list's end too (its bottom margin), where
    // the list is long enough to scroll.
    function showCurrentRow() {
        const row = root.currentSelectedRow();
        if (row < 0) {
            return;
        }
        root.list.positionViewAtIndex(row, ListView.Contain);
        const item = root.list.itemAtIndex(row);
        if (item === null || !root.list.interactive) {
            return;
        }
        const covered = item.y + item.height - (root.list.contentY + root.list.height - root.list.bottomMargin);
        if (covered > 0) {
            root.list.contentY += Math.max(0, Math.min(covered, item.y - root.list.contentY));
        }
    }

    // The row a key moves to; -1 for a key that moves nowhere.
    function rowFor(key) {
        const last = root.list.count - 1;
        const from = root.currentRow();
        const item = from >= 0 ? root.list.itemAtIndex(from) : null;
        const page = item !== null && item.height > 0
            ? Math.max(1, Math.floor((root.list.height - root.list.bottomMargin) / item.height)) : 1;
        // From nowhere, any of them starts with the first row in sight.
        const first = Math.max(0, root.list.indexAt(1, root.list.contentY + 1));
        switch (key) {
        case Qt.Key_Home:
            return 0;
        case Qt.Key_End:
            return last;
        case Qt.Key_Up:
            return from < 0 ? first : Math.max(0, from - 1);
        case Qt.Key_Down:
            return from < 0 ? first : Math.min(last, from + 1);
        case Qt.Key_PageUp:
            return from < 0 ? first : Math.max(0, from - page);
        case Qt.Key_PageDown:
            return from < 0 ? first : Math.min(last, from + page);
        }
        return -1;
    }

    // Of the row the keyboard is on, selected first where it was not, as a
    // right click does.
    function openMenu() {
        const row = root.currentRow();
        if (row < 0) {
            return;
        }
        if (root.currentSelectedRow() !== row) {
            root.selectRow(row);
        }
        root.showCurrentRow();
        const item = root.list.itemAtIndex(row);
        if (item !== null) {
            root.menuRequested(item);
        }
    }

    // Something in a row, or over the list, is being typed in.
    function typing() {
        const item = root.list.Window.activeFocusItem;
        return item !== null && item !== undefined && item.cursorPosition !== undefined;
    }

    // Accepts the key when it did something with it.
    function press(event) {
        event.accepted = false;
        if (root.busy) {
            return;
        }
        // On a Mac Command, which Qt calls Control.
        if (event.key === Qt.Key_A && event.modifiers === Qt.ControlModifier && root.list.count > 0) {
            followTimer.stop();
            root.tracks.selectAll();
            event.accepted = true;
            return;
        }
        if ((event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) !== 0 || root.list.count === 0) {
            return;
        }
        if (event.key === Qt.Key_Delete || (root.backspaceDeletes && event.key === Qt.Key_Backspace)) {
            if ((event.modifiers & Qt.ShiftModifier) !== 0 || root.tracks.selectedCount === 0 || root.dragging
                    || root.typing()) {
                return;
            }
            // Held down it counts once.
            if (!event.isAutoRepeat) {
                followTimer.stop();
                root.deleteRequested();
            }
            event.accepted = true;
            return;
        }
        if (event.key === Qt.Key_Escape) {
            if (!root.escapeWanted && root.tracks.selectedCount > 0) {
                followTimer.stop();
                root.tracks.clearSelection();
                event.accepted = true;
            }
            return;
        }
        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
            if (root.tracks.selectedCount === 1) {
                followTimer.stop();
                root.detailsRequested(root.tracks.currentSourceId);
                event.accepted = true;
            }
            return;
        }
        if (event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier) !== 0)) {
            root.openMenu();
            event.accepted = true;
            return;
        }
        const row = root.rowFor(event.key);
        if (row < 0) {
            return;
        }
        root.selectRow(row, (event.modifiers & Qt.ShiftModifier) !== 0);
        root.showCurrentRow();
        followTimer.restart();
        event.accepted = true;
    }
}
