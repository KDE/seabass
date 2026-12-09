// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Driving Tab and Shift+Tab through a long list with real key events,
// the way a page's keyboard user meets it (#268): every row is reached
// in order, the focused control is checked after EVERY key press and is
// fully in view above the bottom margin the Save button floats over, and
// at either end the focus leaves the list. Qt's own Tab only reaches the
// rows made so far, so without the list's help a walk like this leaves
// the list at the last row in sight.
//
//     import "TabWalk.js" as TabWalk
//     const expected = [{row: 0, name: "rowTick"}, {row: 1, name: "rowTick"}, ...];
//     TabWalk.walkSequence(testCase, list, expected, 1);
//     TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
//     TabWalk.enterFromAbove(testCase, list, stageButton, firstBox);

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

// The item with the keyboard now.
function focused(list) {
    const w = list.Window.window;
    return w ? w.activeFocusItem : null;
}

function name(item) {
    return item ? String(item.objectName || item) : "nothing";
}

// The box wholly in view, and clear of the bottom margin the floating
// Save button floats over (positionViewAtIndex Contain ignores it).
// Measured against the content's origin minus contentY, so it holds
// right after the scroll, before the view polishes.
function inView(list, box) {
    const y = box.mapToItem(list.contentItem, 0, 0).y - list.contentY;
    return y >= -1 && y + box.height <= list.height - list.bottomMargin + 1;
}

// One Tab (step 1) or Shift+Tab (step -1) press.
function press(t, step) {
    t.keyClick(step > 0 ? Qt.Key_Tab : Qt.Key_Backtab,
               step > 0 ? Qt.NoModifier : Qt.ShiftModifier);
}

// The expected control {row, name}: the row must have been made by the
// walk, the box found in it. `n` picks the n-th box of that name in the
// row (a row can hold several, one per cue line or copy card).
function resolve(t, list, entry) {
    const row = list.itemAtIndex(entry.row);
    t.verify(row !== null, "row " + entry.row + " is made");
    const boxes = row ? findAll(row, entry.name) : [];
    const box = boxes.length > (entry.n || 0) ? boxes[entry.n || 0] : null;
    t.verify(box !== null, "row " + entry.row + " has box '" + entry.name + "'"
             + (entry.n ? " number " + entry.n : ""));
    return box;
}

// Every descendant with the objectName, in child order (top to bottom
// for a column of cards).
function findAll(item, objectName) {
    const found = [];
    const descend = (it) => {
        for (let k = 0; k < it.children.length; ++k) {
            const c = it.children[k];
            if (c.objectName === objectName) {
                found.push(c);
            }
            descend(c);
        }
    };
    if (item) {
        descend(item);
    }
    return found;
}

// The visible, enabled button with exactly this text, anywhere under
// root: the control above the list, found by what it says so the test
// does not depend on an objectName.
function findButton(root, text) {
    let found = null;
    const descend = (it) => {
        for (let k = 0; k < it.children.length; ++k) {
            const c = it.children[k];
            if (!found && c.visible && c.enabled && typeof c.text === "string" && c.text === text) {
                found = c;
            }
            descend(c);
        }
    };
    if (root) {
        descend(root);
    }
    return found;
}

// Walks the exact sequence of controls `expected` ([{row, name}, ...])
// with one key press per entry, starting on the first entry's control.
// After EVERY press: where the focus went, and that the focused control
// is fully in view above the bottom margin.
function walkSequence(t, list, expected, step) {
    t.verify(expected.length > 0, "a walk needs controls to walk to");
    const start = resolve(t, list, expected[0]);
    start.forceActiveFocus(Qt.OtherFocusReason);
    t.verify(focused(list) === start, "the walk starts on " + name(start));
    for (let n = 1; n < expected.length; ++n) {
        press(t, step);
        const want = resolve(t, list, expected[n]);
        const f = focused(list);
        t.verify(f === want, "press " + n + " of " + (step > 0 ? "Tab" : "Shift+Tab")
                 + " goes to " + name(want) + " (row " + expected[n].row + "), not " + name(f));
        const y = want.mapToItem(list.contentItem, 0, 0).y - list.contentY;
        const row = list.itemAtIndex(expected[n].row);
        t.verify(inView(list, want), "press " + n + " (row " + expected[n].row + "): " + name(want)
                 + " is fully in view above the bottom margin: y=" + y
                 + ", in row at " + (row ? want.mapToItem(row, 0, 0).y : -1) + " of height " + (row ? row.height : -1)
                 + ", bottom=" + (y + want.height) + ", clear of " + (list.height - list.bottomMargin)
                 + ", contentY=" + list.contentY + ", contentHeight=" + list.contentHeight
                 + ", list height=" + list.height + ", bottomMargin=" + list.bottomMargin);
    }
}

// Presses Tab (step 1) or Shift+Tab (step -1) on until the focus is
// outside the list, and checks it got there: at either end the focus
// leaves the list instead of cycling back into it.
function tabOut(t, list, step, why) {
    for (let n = 0; n < 8; ++n) {
        if (!inside(list, focused(list))) {
            return;
        }
        press(t, step);
    }
    t.verify(!inside(list, focused(list)), why);
}

// Coming in from outside: Tab from a control above the list lands on the
// first usable row's first box, wherever the list is scrolled to;
// Shift+Tab from a control below it on the last usable row's last box.
// `boxOf` is called after the press, when the row has been made.
function enterFromAbove(t, list, above, boxOf) {
    above.forceActiveFocus(Qt.OtherFocusReason);
    t.verify(focused(list) === above, "the walk starts outside the list, on " + name(above));
    press(t, 1);
    const want = boxOf();
    t.verify(want !== null, "the expected box exists");
    const f = focused(list);
    t.verify(f === want, "Tab in from " + name(above) + " lands on " + name(want)
             + ", not " + name(f));
    t.verify(inView(list, want), name(want) + " is fully in view above the bottom margin");
}

function enterFromBelow(t, list, below, boxOf) {
    below.forceActiveFocus(Qt.OtherFocusReason);
    t.verify(focused(list) === below, "the walk starts outside the list, on " + name(below));
    press(t, -1);
    const want = boxOf();
    t.verify(want !== null, "the expected box exists");
    const f = focused(list);
    t.verify(f === want, "Shift+Tab in from " + name(below) + " lands on " + name(want)
             + ", not " + name(f));
    t.verify(inView(list, want), name(want) + " is fully in view above the bottom margin");
}
