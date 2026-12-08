// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A ListView whose rows Tab reaches all of, however long the list is.
// Qt's own Tab only knows the rows made so far, so in a long list a
// quick Tab from the last row in sight leaves the list instead of
// reaching the next row, and nothing scrolls the focused box into
// view. Each row's delegate carries the box(es) it can take the
// keyboard on in a `tabBoxes` property (one Item, or a list of them in
// the order Tab meets them inside the row), and every one of those boxes
// routes Tab and Shift+Tab through focusNextBox (a key event does not
// reach a parent item, so each box hands it on itself):
//
//     Keys.onTabPressed: (event) => event.accepted = list.focusNextBox(row.index, 1)
//     Keys.onBacktabPressed: (event) => event.accepted = list.focusNextBox(row.index, -1)
//
// focusNextBox makes the next row when it is not there yet, scrolls it
// into view and hands the keyboard to its first (last, going back)
// usable box; rows whose boxes are all hidden or disabled are passed
// over. Inside a row with several boxes Qt's own Tab still walks them.
// At either end of the list the focus leaves it, to the next control
// in the window's chain outside the list. From -1 or count, focusNextBox
// comes in at the first or the last row.
ListView {
    id: list

    // The box of a row, by its index. The default reads the delegate's
    // `tabBoxes`; set this when a row's boxes are not a plain property
    // of the delegate root.
    property var boxOfRow: (index) => itemAtIndex(index)?.tabBoxes ?? null

    function boxesOf(index) {
        const boxes = boxOfRow(index);
        if (!boxes) {
            return [];
        }
        return Array.isArray(boxes) ? boxes : [boxes];
    }

    function usable(box) {
        if (box === null || !box.visible || !box.enabled) {
            return false;
        }
        // A box inside a hidden parent (a continuation row's cover, say)
        // still reports its own visible: true, so walk up to the list.
        let at = box.parent;
        while (at && at !== list) {
            if (!at.visible) {
                return false;
            }
            at = at.parent;
        }
        return true;
    }

    // Tab and Shift+Tab from the box of row `from` (or from outside the
    // list, at -1 or count) to the next usable box, row by row. False:
    // nowhere to go, Qt's own Tab takes it.
    function focusNextBox(from, step) {
        const boxes = from >= 0 && from < count ? boxesOf(from) : [];
        const active = list.Window.window ? list.Window.window.activeFocusItem : null;
        let pos = -1;
        let firstUsable = -1;
        let lastUsable = -1;
        for (let k = 0; k < boxes.length; ++k) {
            if (boxes[k] === active) {
                pos = k;
            }
            if (usable(boxes[k])) {
                if (firstUsable < 0) {
                    firstUsable = k;
                }
                lastUsable = k;
            }
        }
        // Inside a row with several usable boxes, Qt's own Tab goes to the
        // next one of the row; only the row's last usable box (its first,
        // going back) leaves the row through here.
        if (step > 0 && pos >= 0 && pos < lastUsable) {
            return false;
        }
        if (step < 0 && pos > firstUsable && firstUsable >= 0) {
            return false;
        }
        for (let i = from + step; i >= 0 && i < count; i += step) {
            // Makes the row when it is not there yet, and scrolls it
            // into view; the last call before the focus moves is the
            // row that gets the box.
            positionViewAtIndex(i, ListView.Contain);
            const rowBoxes = boxesOf(i);
            const target = step > 0 ? rowBoxes.find(usable)
                                     : rowBoxes.slice().reverse().find(usable);
            if (target) {
                target.forceActiveFocus(step > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason);
                return true;
            }
        }
        return leaveList(pos >= 0 ? active : boxes[0] ?? null, step);
    }

    // Qt's own order of the rows is the order they were made in, so its
    // Tab from the last box could lead back to an earlier one, for
    // ever. Walk the chain by hand to the first control outside the
    // list instead.
    function leaveList(box, step) {
        let item = box ? box.nextItemInFocusChain(step > 0) : null;
        while (item && item !== box) {
            let at = item;
            while (at && at !== list) {
                at = at.parent;
            }
            if (!at) {
                item.forceActiveFocus(step > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason);
                return true;
            }
            item = item.nextItemInFocusChain(step > 0);
        }
        return false;
    }
}
