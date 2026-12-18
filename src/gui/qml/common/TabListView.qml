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
// the order Tab meets them inside the row, opened content included),
// and every one of those boxes routes Tab and Shift+Tab through
// focusNextBox (a key event does not reach a parent item, so each box
// hands it on itself):
//
//     Keys.onTabPressed: (event) => event.accepted = list.focusNextBox(row.index, 1)
//     Keys.onBacktabPressed: (event) => event.accepted = list.focusNextBox(row.index, -1)
//
// focusNextBox walks the row's own boxes itself, then the next row that
// can take the keyboard: which rows those are is decided from the model
// (`rowUsable`), so no delegate is made only to look at it, and only
// the row that gets the keyboard is made and scrolled to, its box
// wholly in view and clear of the bottom margin the Save button floats
// over. Rows without a usable box are passed over. At either end of the
// list the focus leaves it, to the next control in the window's chain
// outside the list. From -1 or count, focusNextBox comes in at the
// first or the last row; the keyboard coming in from outside the list
// is sent there too, whichever row happens to be made.
ListView {
    id: list

    // Room under the last row for the player bar, so a page's last row
    // (and the Save button floating over it) scrolls up above the bar.
    // A page that keeps its own margin adds PlayerBarSpace.height to it.
    bottomMargin: PlayerBarSpace.height

    // The box of a row, by its index. The default reads the delegate's
    // `tabBoxes`; set this when a row's boxes are not a plain property
    // of the delegate root.
    property var boxOfRow: (index) => itemAtIndex(index)?.tabBoxes ?? null

    // Whether row `index` can take the keyboard at all, answered without
    // making the row's delegate: a page whose rows can be wholly unusable
    // (every box hidden or disabled) sets this to a function reading the
    // model, so a list of thousands of rows is walked over in the model,
    // not made row by row to be looked at. The default lets every row
    // through.
    property var rowUsable: (index) => true

    // The item that had the keyboard last, to tell the keyboard coming
    // in from outside the list from walking inside it.
    property Item lastFocus: null

    function boxesOf(index) {
        const boxes = boxOfRow(index);
        if (boxes === null || boxes === undefined) {
            return [];
        }
        return Array.isArray(boxes) ? boxes : [boxes];
    }

    function insideList(item) {
        let at = item;
        while (at) {
            if (at === list) {
                return true;
            }
            at = at.parent;
        }
        return false;
    }

    function usable(box) {
        if (box === null || box === undefined || !box.visible || !box.enabled) {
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
    // list, at -1 or count) to the next usable box. False: nowhere to go
    // inside the list, Qt's own Tab takes it.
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
        // The next usable box inside the same row, when there is one:
        // Qt's own Tab would walk the window's chain, which knows only
        // the rows made so far, so the row's own boxes are walked here.
        if (step > 0 && pos >= 0 && pos < lastUsable) {
            return focusBox(boxes.slice(pos + 1).find(usable), step);
        }
        if (step < 0 && firstUsable >= 0 && pos > firstUsable) {
            return focusBox(boxes.slice(0, pos).reverse().find(usable), step);
        }
        // The next row that can take the keyboard, decided from the model
        // so that no delegate is made only to look at it. Only the row
        // that gets the box is made, and scrolled to.
        for (let i = from + step; i >= 0 && i < count; i += step) {
            if (!rowUsable(i)) {
                continue;
            }
            positionViewAtIndex(i, ListView.Contain);
            const rowBoxes = boxesOf(i);
            const target = step > 0 ? rowBoxes.find(usable)
                                     : rowBoxes.slice().reverse().find(usable);
            if (target) {
                return focusBox(target, step);
            }
        }
        // No further row can take the keyboard: the list is not scrolled
        // and the focus goes on to the next control outside it.
        return leaveList(pos >= 0 ? active : boxes[0] ?? null, step);
    }

    function focusBox(box, step) {
        if (!box) {
            return false;
        }
        scrollBoxIntoView(box);
        keptInView = box;
        box.forceActiveFocus(step > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason);
        return true;
    }

    // The box the walk last scrolled to. A page can change the list's
    // height after that (a header folding or unfolding eases over a few
    // hundred milliseconds), and a box put at the bottom of a list that
    // then gets shorter is left below the bottom margin. So the box is
    // scrolled to again whenever the height changes while it still has
    // the keyboard, until the user scrolls on their own.
    property Item keptInView: null
    onHeightChanged: {
        if (keptInView && keptInView.activeFocus) {
            scrollBoxIntoView(keptInView);
        }
    }
    onMovementStarted: keptInView = null

    // Scrolls so the box is wholly in view and clear of the bottom margin
    // the floating Save button floats over: positionViewAtIndex(Contain)
    // only sees to the row's edge and ignores bottomMargin, and an opened
    // row can be taller than the page, so the control itself is scrolled
    // to, not just its row. Measured in the content's own coordinates,
    // where a just-assigned contentY is already accounted for.
    function scrollBoxIntoView(box) {
        // A row just made by positionViewAtIndex is positioned at the next
        // layout; force it, so the box is measured where it really is.
        list.forceLayout();
        const yc = box.mapToItem(list.contentItem, 0, 0).y;
        const clearBottom = list.height - list.bottomMargin;
        const top = yc - list.contentY;
        if (top < 0) {
            // Not clamped to 0: with rows of mixed height the content's
            // origin can sit far below 0, and the box's own y is the
            // only right place to scroll to.
            list.contentY = yc;
        } else if (top + box.height > clearBottom) {
            // The view clamps to its own end, bottom margin included: the
            // last row can be scrolled clear of the Save button that
            // floats over it.
            list.contentY = yc + box.height - clearBottom;
        }
    }

    // Qt's own order of the rows is the order they were made in, so its
    // Tab from the last box could lead back to an earlier one, for
    // ever. Walk the chain by hand to the first control outside the
    // list instead.
    function leaveList(box, step) {
        let item = box ? box.nextItemInFocusChain(step > 0) : null;
        const seen = [];
        while (item && item !== box && !seen.includes(item)) {
            seen.push(item);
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

    // Coming in from outside: Qt's own Tab lands on whichever row happens
    // to be made, wherever the list is scrolled to. When the keyboard
    // enters a row's box from a control outside the list, the reason says
    // which way in: send it to the first (Tab) or the last (Shift+Tab)
    // usable row instead, scrolled into view.
    Connections {
        target: list.Window.window
        function onActiveFocusItemChanged() {
            if (!list) {
                return;
            }
            const w = list.Window.window;
            const f = w ? w.activeFocusItem : null;
            const cameFromOutside = !list.lastFocus || !list.insideList(list.lastFocus);
            list.lastFocus = f;
            if (!f || !list.insideList(f) || !cameFromOutside) {
                return;
            }
            if (f.focusReason === Qt.TabFocusReason) {
                list.focusNextBox(-1, 1);
            } else if (f.focusReason === Qt.BacktabFocusReason) {
                list.focusNextBox(count, -1);
            }
        }
    }

    // Qt's own Tab only lands on a row that already exists; when none of
    // the rows in sight is usable (a screenful of conflict groups, "All
    // off by" rows), the next stop in the chain is this doorway, and the
    // keyboard is sent from it to the first or last usable row, wherever
    // the list is scrolled to. With no usable row at all, focus goes on
    // past the list.
    Control {
        id: doorway
        parent: list
        focusPolicy: Qt.TabFocus
        onActiveFocusChanged: {
            if (!activeFocus) {
                return;
            }
            const step = focusReason === Qt.BacktabFocusReason ? -1 : 1;
            if (!list.focusNextBox(step > 0 ? -1 : list.count, step)) {
                list.leaveList(doorway, step);
            }
        }
    }
}
