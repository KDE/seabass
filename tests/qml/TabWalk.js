// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Driving Tab and Shift+Tab through a long list with real key events,
// the way a page's keyboard user meets it (#268): every row is reached
// in order, the focused control is fully in view, and at either end the
// focus leaves the list. Qt's own Tab only reaches the rows made so
// far, so without the list's help a walk like this leaves the list at
// the last row in sight.
//
//     import "TabWalk.js" as TabWalk
//     TabWalk.walkForward(testCase, list, (i) => list.itemAtIndex(i),
//                         (row) => findChild(row, "rowTick"), 60);
//     TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");

// True when item is the ancestor itself or one of its descendants.
function inside(ancestor, item) {
    let at = item;
    while (at) {
        if (at === ancestor) {
            return true;
        }
        at = at.parent;
    }
    return false;
}

// Presses Tab (step 1) or Shift+Tab (step -1) until the keyboard sits on
// a control of row i, at most a row's worth of presses plus one, and
// checks that the focused control is then fully in view. rowAt(i) returns
// the row's delegate, null until the list has made it.
function tabToRow(t, list, rowAt, i, step) {
    const key = step > 0 ? Qt.Key_Tab : Qt.Key_Backtab;
    const modifier = step > 0 ? Qt.NoModifier : Qt.ShiftModifier;
    for (let n = 0; n < 8; ++n) {
        const row = rowAt(i);
        if (row !== null && inside(row, list.Window.window.activeFocusItem)) {
            break;
        }
        t.keyClick(key, modifier);
    }
    t.tryVerify(() => rowAt(i) !== null, 2000, "row " + i + " is made");
    const row = rowAt(i);
    const focused = list.Window.window.activeFocusItem;
    t.verify(row !== null && inside(row, focused),
             "the keyboard is on row " + i + ", not on "
             + (focused ? String(focused.objectName || focused) : "nothing"));
    const y = focused.mapToItem(list, 0, 0).y;
    t.verify(y >= -1 && y + focused.height <= list.height + 1,
             "the focused control of row " + i + " is fully in view: y=" + y + ", height=" + focused.height
             + ", list height=" + list.height);
}

// Tab through every row, in order, starting from the first row's first
// box (firstBox of the row's delegate).
function walkForward(t, list, rowAt, firstBox, count) {
    t.tryVerify(() => rowAt(0) !== null, 2000, "the first row is made");
    const box = firstBox(rowAt(0));
    t.verify(box !== null, "the first row has a first box");
    box.forceActiveFocus(Qt.TabFocusReason);
    for (let i = 1; i < count; ++i) {
        tabToRow(t, list, rowAt, i, 1);
    }
}

// Shift+Tab back through every row, in order, starting from the last
// row's last box (lastBox of the row's delegate).
function walkBackward(t, list, rowAt, lastBox, count) {
    t.tryVerify(() => rowAt(count - 1) !== null, 2000, "the last row is made");
    const box = lastBox(rowAt(count - 1));
    t.verify(box !== null, "the last row has a last box");
    box.forceActiveFocus(Qt.BacktabFocusReason);
    for (let i = count - 2; i >= 0; --i) {
        tabToRow(t, list, rowAt, i, -1);
    }
}

// Presses Tab (step 1) or Shift+Tab (step -1) on until the focus is
// outside the list, and checks it got there: at either end the focus
// leaves the list instead of cycling back into it.
function tabOut(t, list, step, why) {
    const key = step > 0 ? Qt.Key_Tab : Qt.Key_Backtab;
    const modifier = step > 0 ? Qt.NoModifier : Qt.ShiftModifier;
    for (let n = 0; n < 8; ++n) {
        if (!inside(list, list.Window.window.activeFocusItem)) {
            return;
        }
        t.keyClick(key, modifier);
    }
    t.verify(!inside(list, list.Window.window.activeFocusItem), why);
}
