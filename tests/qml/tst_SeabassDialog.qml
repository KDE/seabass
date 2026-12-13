// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// What every dialog built on SeabassDialog answers to the keyboard, with
// a footer of plain buttons that declare no key handlers of their own:
// the arrows move the selection (focus and highlight together), Return
// presses it, and a text field in the body keeps its arrows.
TestCase {
    id: testCase
    name: "SeabassDialog"
    width: 600
    height: 400
    visible: true
    when: windowShown

    Component {
        id: plainFooterComponent
        SeabassDialog {
            title: "Plain footer"
            property int firstClicks: 0
            property int secondClicks: 0
            footer: DialogButtonBox {
                Button { objectName: "first"; text: "First"; highlighted: true; onClicked: ++firstClicks }
                Button { objectName: "second"; text: "Second"; onClicked: ++secondClicks }
            }
        }
    }

    Component {
        id: fieldComponent
        SeabassDialog {
            title: "A field in the body"
            TextField { objectName: "field"; text: "abc" }
            footer: DialogButtonBox {
                Button { objectName: "first"; text: "First"; highlighted: true }
                Button { objectName: "second"; text: "Second" }
            }
        }
    }

    Component {
        id: disabledDefaultComponent
        SeabassDialog {
            title: "A default that is not enabled yet"
            TextField { objectName: "field" }
            footer: DialogButtonBox {
                Button { objectName: "ok"; text: "OK"; enabled: false }
                Button { objectName: "cancel"; text: "Cancel" }
            }
        }
    }

    // A dialog that marks a default of its own which cannot be pressed
    // yet, the way MessageDialog does with acceptEnabled: false.
    Component {
        id: ownDisabledDefaultComponent
        SeabassDialog {
            title: "Own default off at opening"
            headline: "Nothing to act on yet."
            property int okClicks: 0
            property int cancelClicks: 0
            footer: DialogButtonBox {
                Button { id: okButton; objectName: "ok"; text: "OK"; enabled: false
                         onClicked: ++okClicks }
                Button { objectName: "cancel"; text: "Cancel"; onClicked: ++cancelClicks }
            }
            Component.onCompleted: markFooterDefault(okButton)
        }
    }

    Component {
        id: summaryComponent
        OperationSummaryDialog {}
    }
    Component {
        id: messageComponent
        MessageDialog { title: "Message"; headline: "One line."; acceptObjectName: "okButton" }
    }
    Component {
        id: lowFieldComponent
        SeabassDialog {
            title: "A field under a long text"
            TextField { objectName: "field" }
            footer: DialogButtonBox {
                Button { objectName: "okButton"; text: "OK" }
            }
        }
    }

    function sentences(count) {
        return Array(count).fill("On 4 restored tracks, Engine keeps the grid it has.").join(" ");
    }

    // Laid out: until then a wrapped text still has the height of a line.
    function settle(label) {
        tryVerify(() => label.width > 0 && label.lineCount > 3, 2000, "wrapped: " + label.lineCount + " lines");
        waitForPolish(label.Window.window);
    }

    // The text's bottom edge in the window is above the buttons and inside
    // the dialog, and the dialog is inside the window.
    function verifyTextFits(dialog, label, what) {
        settle(label);
        const bottomOf = (item) => item.mapToItem(null, 0, item.height).y;
        const numbers = () => what + ": text to " + bottomOf(label) + ", buttons from "
            + dialog.footer.mapToItem(null, 0, 0).y + ", dialog " + dialog.y + " to " + (dialog.y + dialog.height)
            + ", window " + dialog.parent.height;
        tryVerify(() => label.height > 0 && label.height >= label.contentHeight
                  && bottomOf(label) <= dialog.footer.mapToItem(null, 0, 0).y
                  && bottomOf(label) <= bottomOf(dialog.background), 2000, numbers());
        tryVerify(() => dialog.y >= 0 && bottomOf(dialog.footer) <= dialog.parent.height, 2000, numbers());
    }

    function test_aLongTextFits_data() {
        return [
            {tag: "save summary", component: summaryComponent, label: "detailLabel",
             set: (dialog, text) => dialog.summary = {written: 8, total: 8, unit: "tracks", verb: "saved", notes: text}},
            {tag: "message", component: messageComponent, label: "messageDetailLabel",
             set: (dialog, text) => dialog.detailText = text},
        ];
    }

    // Set before the dialog opens or while it is open, the text fits; and
    // the dialog gets smaller again with it.
    function test_aLongTextFits(row) {
        const before = createTemporaryObject(row.component, testCase);
        row.set(before, sentences(8));
        before.open();
        tryCompare(before, "opened", true);
        verifyTextFits(before, findChild(before, row.label), "set before opening");
        before.close();
        tryCompare(before, "visible", false);

        const during = createTemporaryObject(row.component, testCase);
        row.set(during, "Short.");
        during.open();
        tryCompare(during, "opened", true);
        waitForPolish(during.contentItem.Window.window);
        const small = during.height;
        row.set(during, sentences(8));
        verifyTextFits(during, findChild(during, row.label), "set while open");
        row.set(during, "Short.");
        tryVerify(() => during.height === small, 2000, "small again: " + during.height + ", was " + small);
        during.close();
        tryCompare(during, "visible", false);
    }

    // Taller than the window: the buttons stay in the window, and the
    // wheel brings the end of the text above them.
    function test_aTextTallerThanTheWindowScrolls(row) {
        const dialog = createTemporaryObject(row.component, testCase);
        row.set(dialog, sentences(60));
        dialog.open();
        tryCompare(dialog, "opened", true);
        const label = findChild(dialog, row.label);
        settle(label);
        verify(label.height > dialog.parent.height, "taller than the window: " + label.height);
        tryVerify(() => dialog.y >= 0 && dialog.y + dialog.height <= dialog.parent.height, 2000,
                  "the dialog is in the window: " + dialog.y + " and " + dialog.height);
        const scroller = findChild(dialog, "seabassDialogScroller");
        verify(scroller !== null, "the body scrolls");
        compare(scroller.clip, true, "nothing drawn over the buttons");
        verify(scroller.mapToItem(null, 0, scroller.height).y <= dialog.footer.mapToItem(null, 0, 0).y);
        compare(scroller.contentY, 0, "opened at the top");
        for (let i = 0; i < 100 && !scroller.atYEnd; ++i) {
            mouseWheel(scroller, scroller.width / 2, scroller.height / 2, 0, -240);
            wait(20);
        }
        tryCompare(scroller, "atYEnd", true);
        verifyTextFits(dialog, label, "scrolled to the end");
        dialog.close();
        tryCompare(dialog, "visible", false);
        dialog.open();
        tryCompare(dialog, "opened", true);
        compare(scroller.contentY, 0, "at the top again at the next opening");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }
    function test_aTextTallerThanTheWindowScrolls_data() {
        return test_aLongTextFits_data();
    }

    // The keyboard moving to a control under the fold brings it into view.
    function test_aFocusedFieldIsScrolledIntoView() {
        const dialog = createTemporaryObject(lowFieldComponent, testCase);
        dialog.detailText = sentences(60);
        dialog.open();
        tryCompare(dialog, "opened", true);
        settle(findChild(dialog, "messageDetailLabel"));
        const field = findChild(dialog, "field");
        const top = () => field.mapToItem(null, 0, 0).y;
        const buttons = () => dialog.footer.mapToItem(null, 0, 0).y;
        verify(top() > buttons(), "under the fold");
        field.forceActiveFocus();
        tryVerify(() => top() > dialog.y && top() + field.height <= buttons(), 2000, "in view");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // A click on the text hands the keyboard back to the field under the
    // fold, and the text clicked on stays where it is.
    function test_aClickOnTheTextDoesNotScroll() {
        const dialog = createTemporaryObject(lowFieldComponent, testCase);
        dialog.detailText = sentences(60);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const label = findChild(dialog, "messageDetailLabel");
        settle(label);
        const scroller = findChild(dialog, "seabassDialogScroller");
        const field = findChild(dialog, "field");
        field.forceActiveFocus();
        tryVerify(() => scroller.contentY > 0, 2000, "scrolled to the field");
        scroller.contentY = 0;
        mouseClick(label, 20, 20);
        tryCompare(field, "activeFocus", true, 2000, "the field has the keyboard again");
        // The scroll is a call put off; this one runs after it.
        let settled = false;
        Qt.callLater(() => { settled = true; });
        tryVerify(() => settled);
        compare(scroller.contentY, 0, "and the text has not moved");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // A relayout of the button box, as a button joining it, its alignment
    // changing or it being shown again would cause.
    function relayout(box) {
        const was = box.alignment;
        box.alignment = Qt.AlignLeft | Qt.AlignVCenter;
        wait(50);
        box.alignment = was;
        wait(50);
    }

    // The default survives a relayout of the box. Since Qt 6.11 the box
    // re-highlights on every polish from its own defaultButton, and a
    // highlight assigned without it was wiped: the Create Playlist
    // dialog lost OK as its default whenever the box laid itself out
    // again after opening.
    function test_theDefaultSurvivesARelayout() {
        const dialog = createTemporaryObject(plainFooterComponent, testCase);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const first = findChild(dialog.footer, "first");
        const second = findChild(dialog.footer, "second");
        tryCompare(first, "activeFocus", true, 5000, "the declared default takes the focus");
        relayout(dialog.footer);
        compare(first.highlighted, true, "the declared default, after a relayout");
        compare(second.highlighted, false);
        // The relayout also takes the keyboard focus out of the footer
        // (Qt 6.11's box focuses only a default of its own); given back,
        // the arrows walk on from the default.
        first.forceActiveFocus();
        keyClick(Qt.Key_Right);
        compare(second.highlighted, true);
        relayout(dialog.footer);
        compare(second.highlighted, true, "the selection, after a relayout");
        compare(first.highlighted, false);
        dialog.close();

        // A default marked while it cannot be pressed yet (no name typed):
        // marked all the same, and kept.
        const asking = createTemporaryObject(disabledDefaultComponent, testCase);
        asking.open();
        tryCompare(asking, "opened", true);
        const ok = findChild(asking.footer, "ok");
        const cancel = findChild(asking.footer, "cancel");
        // After the dialog's own pick on opening (the last enabled button),
        // as Create Playlist marks it.
        tryCompare(cancel, "activeFocus", true);
        asking.markFooterDefault(ok);
        relayout(asking.footer);
        compare(ok.highlighted, true, "the disabled default stays marked");
        compare(cancel.highlighted, false);
        asking.close();
    }

    // The footer view's current item follows whichever button has the
    // focus, however it got there. Every style lays the buttons out in a
    // ListView, a focus scope that hands the focus to its current item on
    // a relayout; under the macOS button order a stale current item
    // (Cancel) took the focus from the default, and Return pressed Cancel.
    function test_theFooterViewFollowsTheFocusedButton() {
        const dialog = createTemporaryObject(plainFooterComponent, testCase);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const first = findChild(dialog.footer, "first");
        const second = findChild(dialog.footer, "second");
        const view = dialog.footer.contentItem;
        const model = dialog.footer.contentModel;
        verify(view && typeof view.currentIndex === "number", "the footer is a view");
        const indexOf = button => {
            for (let i = 0; i < model.count; ++i) {
                if (model.get(i) === button) { return i; }
            }
            return -1;
        };
        tryCompare(first, "activeFocus", true, 5000);
        compare(view.currentIndex, indexOf(first), "the default, on opening");
        // Focus that arrives without the dialog's own helpers, as a click
        // or Tab gives it.
        second.forceActiveFocus();
        compare(view.currentIndex, indexOf(second), "a button focused from outside");
        keyClick(Qt.Key_Left);
        compare(view.currentIndex, indexOf(first), "after the arrows");
        first.forceActiveFocus();
        second.forceActiveFocus();
        relayout(dialog.footer);
        // Qt 6.11's box takes the focus out of the footer on a relayout in
        // the Linux styles (see test_theDefaultSurvivesARelayout); the
        // macOS style keeps it on the current item. Either way it must
        // not land on the first button, the view's original current item.
        verify(!first.activeFocus, "the relayout does not give the focus back to the first button");
        if (Qt.platform.os === "osx") {
            verify(second.activeFocus, "the macOS style keeps the focus on the focused button");
        }
        if (second.activeFocus) {
            compare(view.currentIndex, indexOf(second), "after a relayout");
        }
        dialog.close();
    }

    // A dialog whose own default cannot be pressed at opening (a
    // MessageDialog with acceptEnabled: false, CleanupPage) keeps that
    // default: the last-button fallback is not made the default in its
    // place, and once the own one can be pressed it is the default again,
    // so Return takes it.
    function test_anOwnDefaultOffAtOpeningIsNotReplaced() {
        const dialog = createTemporaryObject(ownDisabledDefaultComponent, testCase);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const ok = findChild(dialog.footer, "ok");
        const cancel = findChild(dialog.footer, "cancel");
        compare(dialog.footerOwnDefault, ok, "the dialog's own default is remembered");
        // The opening pick runs deferred (Qt.callLater in onOpened); run
        // it directly so the assertions do not race it.
        dialog.focusDefaultFooterButton();
        compare(dialog.footerDefaultButton, ok,
                "the own default stays the default while it cannot be pressed");
        compare(ok.highlighted, true);
        compare(cancel.highlighted, false, "no other button is made the default in its place");
        // Return with the focus on the dialog's text presses nothing while
        // the default cannot be pressed.
        const message = findChild(dialog, "messageLabel");
        message.forceActiveFocus();
        tryCompare(message, "activeFocus", true);
        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 0);
        compare(dialog.cancelClicks, 0, "Return presses nothing, not the fallback button");
        // Once the own default can be pressed, it is the default again and
        // Return takes it.
        ok.enabled = true;
        compare(dialog.footerDefaultButton, ok);
        compare(ok.highlighted, true);
        compare(cancel.highlighted, false);
        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 1, "Return takes the own default once it can be pressed");
        compare(dialog.cancelClicks, 0);
        dialog.close();
    }

    function test_theArrowsMoveTheSelectionAndReturnPressesIt() {
        const dialog = createTemporaryObject(plainFooterComponent, testCase);
        verify(dialog !== null);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const first = findChild(dialog.footer, "first");
        const second = findChild(dialog.footer, "second");
        // The declared default takes the focus on opening, and the walk
        // starts there.
        tryCompare(first, "activeFocus", true, 5000, "the declared default is focused");
        compare(first.highlighted, true);
        keyClick(Qt.Key_Right);
        compare(second.activeFocus, true, "Right moves the focus to the next button");
        compare(second.highlighted, true, "and the highlight goes with it");
        compare(first.highlighted, false);
        keyClick(Qt.Key_Left);
        compare(first.activeFocus, true, "Left moves it back");
        compare(first.highlighted, true);
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Return);
        compare(dialog.secondClicks, 1, "Return presses the selected button");
        compare(dialog.firstClicks, 0);
        dialog.close();
    }

    function test_aFieldInTheBodyKeepsItsArrows() {
        const dialog = createTemporaryObject(fieldComponent, testCase);
        verify(dialog !== null);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const field = findChild(dialog, "field");
        const first = findChild(dialog.footer, "first");
        const second = findChild(dialog.footer, "second");
        tryCompare(first, "activeFocus", true, 5000, "the declared default is focused first");
        field.forceActiveFocus();
        tryCompare(field, "activeFocus", true);
        field.cursorPosition = 3;
        keyClick(Qt.Key_Left);
        compare(field.cursorPosition, 2, "Left moved the cursor");
        compare(field.activeFocus, true, "and the focus stayed in the field");
        compare(first.activeFocus, false);
        dialog.close();
    }
}
