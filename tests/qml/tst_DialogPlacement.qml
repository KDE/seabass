// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Where a dialog built on SeabassDialog sits and how it is moved: centred
// on the window whatever item declares it, moved by dragging an empty
// part of it (never by a button or by text that can be selected), kept
// inside the window, and centred again on the next open. Its headline
// and detail can be selected, and the keyboard still answers as before.
TestCase {
    id: testCase
    name: "DialogPlacement"
    width: 800
    height: 600
    visible: true
    when: windowShown

    // A small item in the window's top left corner, and a strip along its
    // bottom: a dialog centred on whatever declares it sat in either.
    Item {
        id: corner
        x: 0
        y: 0
        width: 120
        height: 80
    }
    Item {
        id: bottomStrip
        x: 0
        y: 500
        width: 800
        height: 100
    }

    Component {
        id: dialogComponent
        SeabassDialog {
            title: "Where it sits"
            headline: "A headline with enough words in it to be selected by the mouse."
            detailText: "And a detail under it, which can be selected too."
            property int okClicks: 0
            footer: DialogButtonBox {
                Button { objectName: "ok"; text: "OK"; highlighted: true; onClicked: ++okClicks }
                Button { objectName: "cancel"; text: "Cancel"; DialogButtonBox.buttonRole: DialogButtonBox.RejectRole }
            }
        }
    }

    function window() {
        return testCase.Window.window;
    }

    // The dialog's frame in window coordinates.
    function frame(dialog) {
        return dialog.background.mapToItem(null, 0, 0, dialog.background.width, dialog.background.height);
    }

    function openSettled(dialog) {
        dialog.open();
        tryCompare(dialog, "opened", true);
        verify(waitForPolish(window()));
        // The enter transition scales the frame; read it once that is over.
        tryVerify(() => Math.abs(frame(dialog).width - dialog.width) < 0.5, 5000, "the open has finished");
        // So has the step `opened` queues, which gives a button the focus:
        // under load it came after the case's first click (#237).
        tryCompare(dialog, "focusSettled", true);
    }

    // A drag that starts on `item` at (x, y) and moves the pointer by
    // (dx, dy) in the window. Sent to the window, not to the item:
    // TestCase.mouseDrag maps each step through the item, and an item that
    // moves with the drag would have the later steps land further away.
    function dragFrom(item, x, y, dx, dy) {
        const at = item.mapToItem(testCase, x, y);
        const step = Qt.styleHints.startDragDistance + 1;
        mousePress(testCase, at.x, at.y);
        mouseMove(testCase, at.x + Math.sign(dx) * step, at.y + Math.sign(dy) * step, -1, Qt.LeftButton);
        mouseMove(testCase, at.x + dx / 2, at.y + dy / 2, -1, Qt.LeftButton);
        mouseMove(testCase, at.x + dx, at.y + dy, -1, Qt.LeftButton);
        mouseRelease(testCase, at.x + dx, at.y + dy);
    }

    // Geometry is snapped, and may be fractional under another style, font
    // or device pixel ratio: equal to within a pixel.
    function near(actual, expected, message) {
        verify(Math.abs(actual - expected) <= 1, message + ": " + actual + ", expected " + expected);
    }

    function verifyCentred(dialog, message) {
        const r = frame(dialog);
        const w = window();
        verify(Math.abs(r.x + r.width / 2 - w.width / 2) <= 1,
               message + ": centred across the window, at " + r.x + " for " + r.width + " in " + w.width);
        verify(Math.abs(r.y + r.height / 2 - w.height / 2) <= 1,
               message + ": centred down the window, at " + r.y + " for " + r.height + " in " + w.height);
    }

    function test_opensCentredOnTheWindowWhereverItIsDeclared_data() {
        return [
            {tag: "declared in a corner", host: "corner"},
            {tag: "declared along the bottom", host: "bottom"},
        ];
    }

    function test_opensCentredOnTheWindowWhereverItIsDeclared(row) {
        const host = row.host === "corner" ? corner : bottomStrip;
        const dialog = createTemporaryObject(dialogComponent, host);
        verify(dialog !== null);
        openSettled(dialog);
        verifyCentred(dialog, row.tag);

        // Growing while open, it stays centred.
        const before = frame(dialog).height;
        dialog.detailText = "A detail that grows.\nA second line.\nA third.\nAnd a fourth.";
        tryVerify(() => frame(dialog).height > before, 5000, "the dialog grows");
        verify(waitForPolish(window()));
        verifyCentred(dialog, row.tag + ", grown");
    }

    // The same room on every side of the body, under any style: Windows'
    // FluentWinUI3 sets a Dialog's top and bottom padding itself (12 and
    // 23), which a plain `padding` does not reach (#230). The suite runs
    // under the app's own style, so on Windows this is FluentWinUI3.
    function test_theSameRoomOnEverySide() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        verify(dialog !== null);
        openSettled(dialog);
        verify(dialog.padding > 0);
        compare(dialog.topPadding, dialog.padding, "top");
        compare(dialog.bottomPadding, dialog.padding, "bottom");
        compare(dialog.leftPadding, dialog.padding, "left");
        compare(dialog.rightPadding, dialog.padding, "right");
    }

    // Dragged by its title and by its empty padding it moves by the
    // distance dragged; never out of the window; and it stays where it
    // was put until it closes. Opened again, it is centred.
    function test_movesByItsEmptyParts() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const start = frame(dialog);

        dragFrom(dialog.header, 20, dialog.header.height / 2, 100, 50);
        verify(waitForPolish(window()));
        let now = frame(dialog);
        near(now.x - start.x, 100, "dragged by the title, it moves across by the distance");
        near(now.y - start.y, 50, "and down");

        // The padding left of the badge, half way down the body.
        const padX = Theme.cardPadding / 2;
        const padY = dialog.header.height + Theme.cardPadding + 4;
        const before = frame(dialog);
        dragFrom(dialog.background, padX, padY, -60, -30);
        verify(waitForPolish(window()));
        now = frame(dialog);
        near(now.x - before.x, -60, "dragged by the padding, it moves across by the distance");
        near(now.y - before.y, -30, "and up");

        // Far past the window's top left, and then its bottom right: it
        // stops at the edge each time.
        dragFrom(dialog.header, 20, dialog.header.height / 2, -2000, -2000);
        verify(waitForPolish(window()));
        now = frame(dialog);
        // Inside the style's margins, which the popup keeps to as well.
        const margin = Math.max(0, dialog.margins);
        near(now.x, margin, "not out of the window on the left");
        near(now.y, margin, "nor at the top");
        dragFrom(dialog.header, 20, dialog.header.height / 2, 2000, 2000);
        verify(waitForPolish(window()));
        now = frame(dialog);
        near(now.x + now.width, window().width - margin, "nor on the right");
        near(now.y + now.height, window().height - margin, "nor at the bottom");

        // Moved, it stays where it was put as it grows: its top left keeps
        // still, and it stays inside the window.
        dragFrom(dialog.header, 20, dialog.header.height / 2, -200, -150);
        verify(waitForPolish(window()));
        const moved = frame(dialog);
        dialog.detailText = "A detail that grows.\nA second line.\nA third.";
        tryVerify(() => frame(dialog).height > moved.height, 5000, "the dialog grows");
        verify(waitForPolish(window()));
        now = frame(dialog);
        near(now.x, moved.x, "a moved dialog keeps its place as it grows");
        near(now.y, moved.y, "and its top");

        dialog.close();
        tryCompare(dialog, "visible", false);
        openSettled(dialog);
        verifyCentred(dialog, "opened again");
    }

    // A press on a footer button or on the headline is the button's or
    // the text's: dragging from there does not move the dialog.
    function test_controlsAndTextDoNotMoveIt() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const start = frame(dialog);

        const ok = findChild(dialog.footer, "ok");
        dragFrom(ok, ok.width / 2, ok.height / 2, 120, 80);
        verify(waitForPolish(window()));
        compare(frame(dialog).x, start.x, "a drag from a button leaves it where it is");
        compare(frame(dialog).y, start.y);

        const headline = findChild(dialog, "messageLabel");
        verify(headline !== null);
        dragFrom(headline, 2, headline.height / 2, 150, 0);
        verify(waitForPolish(window()));
        compare(frame(dialog).x, start.x, "a drag across the headline leaves it where it is");
        compare(frame(dialog).y, start.y);
        verify(headline.selectedText !== undefined && headline.selectedText.length > 0,
               "and selects text instead: " + headline.selectedText);
    }

    // The headline and the detail can be selected, and neither takes the
    // focus from the default button: it has it on opening, and Return
    // presses it.
    function test_textIsSelectableAndTheKeyboardStaysWithTheButtons() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");

        const headline = findChild(dialog, "messageLabel");
        const detail = findChild(dialog, "messageDetailLabel");
        compare(headline.selectByMouse, true, "the headline can be selected");
        compare(detail.selectByMouse, true, "the detail can be selected");
        compare(headline.text, dialog.headline);
        compare(headline.visible, true);

        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 1, "Return presses the default button");

        // Selecting the detail by mouse selects text.
        dialog.close();
        tryCompare(dialog, "visible", false);
        openSettled(dialog);
        tryCompare(ok, "activeFocus", true, 5000, "the default has the focus again on the next open");
        dragFrom(detail, 2, detail.height / 2, 120, 0);
        verify(detail.selectedText.length > 0, "a drag across the detail selects it");
        dialog.close();
    }

    function findWhere(item, predicate) {
        if (predicate(item)) {
            return item;
        }
        const kids = item.children ? item.children : [];
        for (let i = 0; i < kids.length; ++i) {
            const found = findWhere(kids[i], predicate);
            if (found) {
                return found;
            }
        }
        return null;
    }

    // Text selected with the mouse has the focus, so Ctrl+C copies it;
    // Return still presses the default button.
    function test_returnAfterSelectingTextPressesTheDefault() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");

        const headline = findChild(dialog, "messageLabel");
        dragFrom(headline, 2, headline.height / 2, 150, 0);
        verify(headline.selectedText.length > 0, "the drag selects text: " + headline.selectedText);
        verify(headline.activeFocus, "the selected text has the focus");

        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 1, "Return after a selection presses the default button");

        dragFrom(headline, 2, headline.height / 2, 150, 0);
        verify(headline.selectedText.length > 0, "selected again");
        keyClick(Qt.Key_Enter);
        compare(dialog.okClicks, 2, "and so does Enter");
    }

    // Left and Right after a selection move the footer's selection, from
    // the button selected last.
    function test_arrowsAfterSelectingTextMoveTheFooterSelection() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        const cancel = findChild(dialog.footer, "cancel");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");
        const headline = findChild(dialog, "messageLabel");

        dragFrom(headline, 2, headline.height / 2, 150, 0);
        verify(headline.selectedText.length > 0, "the drag selects text");
        verify(headline.activeFocus, "the selected text has the focus");
        keyClick(Qt.Key_Right);
        compare(cancel.activeFocus, true, "Right moves the selection from OK to Cancel");
        compare(cancel.highlighted, true, "and the highlight with it");
        compare(ok.highlighted, false);

        const detail = findChild(dialog, "messageDetailLabel");
        dragFrom(detail, 2, detail.height / 2, 120, 0);
        verify(detail.selectedText.length > 0, "the drag selects the detail");
        verify(detail.activeFocus, "the selected detail has the focus");
        keyClick(Qt.Key_Left);
        compare(ok.activeFocus, true, "Left moves it back from Cancel to OK");
        compare(ok.highlighted, true);
        compare(dialog.okClicks, 0, "the arrows press nothing");
    }

    Component {
        id: typedConfirmComponent
        TypedConfirmDialog {
            title: "Overwrite the drive"
            confirmTarget: "abc"
            warningTitle: "Everything on it is lost"
            warningText: "A warning in the body."
            property int acceptedCount: 0
            property int rejectedCount: 0
            onAccepted: ++acceptedCount
            onRejected: ++rejectedCount
        }
    }

    function footerButton(dialog, text) {
        const buttons = dialog.footer.contentChildren;
        for (let i = 0; i < buttons.length; ++i) {
            if (buttons[i].text === text) {
                return buttons[i];
            }
        }
        return null;
    }

    function selectByDrag(text) {
        dragFrom(text, 2, text.height / 2, Math.min(150, text.width - 4), 0);
        verify(text.selectedText.length > 0, "the drag selects text: " + text.selectedText);
        verify(text.activeFocus, "the selected text has the focus");
    }

    // A dialog with a field to type in: the arrows move the field's
    // cursor, Return there does nothing, and a plain click on the text
    // above the field gives the focus straight back to the field, with
    // its cursor where it was.
    function test_typedConfirmKeepsTypingAfterAClickOnTheStatement() {
        const dialog = createTemporaryObject(typedConfirmComponent, corner);
        openSettled(dialog);
        const field = findChild(dialog, "confirmField");
        const accept = findChild(dialog.footer, "acceptButton");
        verify(field !== null && accept !== null);
        const statement = findWhere(dialog.contentItem, (item) => item.text === "Type abc to confirm");
        verify(statement !== null, "the statement above the field");

        mouseClick(field, field.width / 2, field.height / 2);
        tryCompare(field, "activeFocus", true);
        keyClick("a");
        keyClick("b");
        // Under load the key events are handled after the click returns:
        // wait on the text, not on a sleep (#184).
        tryCompare(field, "text", "ab", 10000, "the keys land in the field");
        keyClick(Qt.Key_Left);
        compare(field.cursorPosition, 1, "Left moves the field's cursor");
        compare(field.activeFocus, true, "and the field keeps the focus");
        keyClick(Qt.Key_Right);
        compare(field.cursorPosition, 2, "Right moves it back");
        compare(field.activeFocus, true);

        mouseClick(statement, 4, statement.height / 2);
        compare(statement.selectedText, "", "a plain click selects nothing");
        tryCompare(field, "activeFocus", true, 10000, "and gives the focus back to the field");
        compare(field.cursorPosition, 2, "with its cursor at the end");
        keyClick("c");
        keyClick("d");
        tryCompare(field, "text", "abcd", 10000, "typing after the click goes on in the field");

        field.text = "abc";
        compare(accept.enabled, true, "the typed name enables the button");
        keyClick(Qt.Key_Return);
        compare(dialog.acceptedCount, 0, "Return in the field accepts nothing");
        compare(dialog.visible, true);
        compare(field.activeFocus, true);
    }

    // The typed field has the keyboard focus the moment the dialog
    // opens, so the name can be typed right away; without a typed
    // confirmation the focus stays on the default button as before.
    Component {
        id: plainConfirmComponent
        TypedConfirmDialog {
            title: "Overwrite the drive"
            needsTypedConfirmation: false
            confirmTarget: "abc"
            warningText: "A warning in the body."
        }
    }
    function test_typedConfirmOpensWithTheFieldFocused() {
        const dialog = createTemporaryObject(typedConfirmComponent, corner);
        openSettled(dialog);
        const field = findChild(dialog, "confirmField");
        const cancel = footerButton(dialog, "Cancel");
        tryCompare(field, "activeFocus", true, 5000, "the typed field has the focus when the dialog opens");
        compare(cancel.activeFocus, false, "not the default button");
        keyClick("a");
        keyClick("b");
        tryCompare(field, "text", "ab", 10000, "the keys land in the field right away");
        keyClick(Qt.Key_Return);
        compare(dialog.acceptedCount, 0, "Return in the field still accepts nothing");
        compare(dialog.visible, true);
        keyClick(Qt.Key_Escape);
        tryCompare(dialog, "visible", false, 5000, "Escape still closes the dialog");

        const plain = createTemporaryObject(plainConfirmComponent, corner);
        openSettled(plain);
        const plainField = findChild(plain, "confirmField");
        const plainCancel = footerButton(plain, "Cancel");
        compare(plainField.visible, false);
        tryCompare(plainCancel, "activeFocus", true, 5000, "without a typed confirmation the default button keeps the focus");
        compare(plainField.activeFocus, false);
    }

    // Someone quicker than the dialog's entrance (#237): what they typed
    // stays, and the focus is not taken from the field or from text being
    // selected. Text only clicked, or a field that had the focus the last
    // time, does not keep it from the default button.
    Component {
        id: slowConfirmComponent
        TypedConfirmDialog {
            id: slowDialog
            title: "Overwrite the drive"
            confirmTarget: "abc"
            warningText: "A warning in the body."
            enter: EntranceAct { dialog: slowDialog }
            SpinBox { objectName: "spin"; editable: true }
        }
    }
    function test_aClickDuringTheEntranceKeepsTheFocus() {
        const dialog = createTemporaryObject(slowConfirmComponent, corner);
        const field = findChild(dialog, "confirmField");
        const accept = findChild(dialog.footer, "acceptButton");
        const cancel = footerButton(dialog, "Cancel");
        const statement = findWhere(dialog.contentItem, (item) => item.text === "Type abc to confirm");
        const openWith = (act) => {
            dialog.enter.actedWhileEntering = false;
            dialog.enter.act = act;
            dialog.open();
            tryCompare(dialog, "opened", true);
            compare(dialog.enter.actedWhileEntering, true, "done while the dialog was coming in");
            wait(50);
        };
        const close = () => {
            dialog.close();
            tryCompare(dialog, "visible", false);
        };

        openWith(() => {
            mouseClick(field);
            keyClick("a");
            keyClick("b");
        });
        compare(field.text, "ab", "the letters typed during the entrance stay");
        compare(field.activeFocus, true, "and the field keeps the focus");
        keyClick("c");
        compare(accept.enabled, true, "the typing goes on in the field");
        compare(dialog.footerDefaultButton, cancel, "the default is Cancel all the same");
        close();

        openWith(() => {});
        compare(field.text, "", "empty at the next opening");
        compare(field.activeFocus, true, "the field takes the focus again at the next opening");
        close();

        openWith(() => selectByDrag(statement));
        verify(statement.selectedText.length > 0);
        compare(statement.activeFocus, true, "selected text keeps the focus");
        close();

        openWith(() => {});
        compare(field.activeFocus, true, "nor does a selection from the last time keep anything from it");
        close();

        openWith(() => mouseClick(statement, 4, statement.height / 2));
        compare(field.activeFocus, true, "nor text that was only clicked during the entrance");
        close();

        // Opened again, with the click on what had the focus the last time.
        const spin = findChild(dialog, "spin");
        for (const times of ["first", "second"]) {
            openWith(() => {
                mouseClick(field);
                keyClick("a");
            });
            compare(field.activeFocus, true, "the field, the " + times + " time");
            keyClick("b");
            compare(field.text, "ab", "typed on, the " + times + " time");
            keyClick(Qt.Key_Escape);
            tryCompare(dialog, "visible", false);
        }
        openWith(() => mouseClick(statement, 4, statement.height / 2));
        compare(field.activeFocus, true, "text only clicked, when the field had the focus the last time");
        close();
        for (const times of ["first", "second"]) {
            openWith(() => selectByDrag(statement));
            verify(statement.selectedText.length > 0, "still selected, the " + times + " time");
            compare(statement.activeFocus, true, "selected text, the " + times + " time");
            close();
        }
        for (const times of ["first", "second"]) {
            openWith(() => mouseClick(spin.contentItem));
            compare(spin.contentItem.activeFocus, true, "a spin box, the " + times + " time");
            close();
        }
        openWith(() => {});
        compare(field.activeFocus, true, "nor a spin box from the last time keeps anything from it");
        // A footer button that had it does not get it back before the
        // default is picked: Return in the entrance presses nothing.
        close();
        let rejected = 0;
        dialog.rejected.connect(() => { ++rejected; });
        openWith(() => keyClick(Qt.Key_Return));
        compare(rejected, 0, "Return during the entrance presses no button from the last time");
        compare(field.activeFocus, true, "and the field has the focus after it");
    }

    // The row that had the focus the last time is gone, the list around it
    // is not: the default button has the focus all the same (#237).
    Component {
        id: rowsDialogComponent
        SeabassDialog {
            property alias rows: rowsRepeater.model
            title: "Rows"
            standardButtons: Dialog.Cancel
            ScrollView {
                Column {
                    Repeater {
                        id: rowsRepeater
                        model: ["one", "two"]
                        delegate: Button {
                            required property string modelData
                            objectName: modelData
                            text: modelData
                        }
                    }
                }
            }
        }
    }
    function test_aRowGoneSinceLastTimeLeavesTheDefaultItsFocus() {
        const dialog = createTemporaryObject(rowsDialogComponent, corner);
        openSettled(dialog);
        const row = findWhere(dialog.contentItem, (item) => item.objectName === "one");
        row.forceActiveFocus();
        compare(row.activeFocus, true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        dialog.rows = ["three"];
        tryVerify(() => findWhere(dialog.contentItem, (item) => item.objectName === "one") === null);
        openSettled(dialog);
        compare(footerButton(dialog, "Cancel").activeFocus, true, "the default button has the focus");
    }

    // With the typed name in and its button enabled, Return on selected
    // text in the body does not press it. The footer's default is Cancel,
    // the last button, which the dialog marks when it opens.
    function test_typedConfirmReturnOnSelectedTextAcceptsNothing() {
        const dialog = createTemporaryObject(typedConfirmComponent, corner);
        openSettled(dialog);
        const field = findChild(dialog, "confirmField");
        const accept = findChild(dialog.footer, "acceptButton");
        const cancel = footerButton(dialog, "Cancel");
        verify(cancel !== null);
        mouseClick(field, field.width / 2, field.height / 2);
        keyClick("a");
        keyClick("b");
        keyClick("c");
        compare(accept.enabled, true, "the typed name enables the button");
        compare(dialog.footerDefaultButton, cancel, "the default is Cancel, not the button that overwrites");

        const statement = findWhere(dialog.contentItem, (item) => item.text === "Type abc to confirm");
        selectByDrag(statement);
        keyClick(Qt.Key_Return);
        compare(dialog.acceptedCount, 0, "Return on the selected statement accepts nothing");
        compare(dialog.rejectedCount, 1, "it presses the default, Cancel");
    }

    // A footer whose default cannot be pressed (a form not ready yet):
    // Return on selected text presses nothing, not another button in its
    // place, and the arrows press nothing either.
    Component {
        id: disabledDefaultComponent
        SeabassDialog {
            title: "Not ready"
            headline: "A headline with enough words in it to be selected by the mouse."
            property bool okEnabled: true
            property int okClicks: 0
            property int otherClicks: 0
            property int cancelClicks: 0
            footer: DialogButtonBox {
                Button { objectName: "ok"; text: "OK"; highlighted: true; enabled: okEnabled; onClicked: ++okClicks }
                Button { objectName: "other"; text: "Other"; onClicked: ++otherClicks }
                Button { objectName: "cancel"; text: "Cancel"; onClicked: ++cancelClicks }
            }
        }
    }

    function test_aDisabledDefaultIsNotStoodInFor() {
        const dialog = createTemporaryObject(disabledDefaultComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");
        dialog.okEnabled = false;
        compare(dialog.footerDefaultButton, ok, "OK is still the default, disabled");

        const headline = findChild(dialog, "messageLabel");
        selectByDrag(headline);
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Enter);
        compare(dialog.otherClicks + dialog.cancelClicks + dialog.okClicks, 0, "Return and Enter press nothing");
        compare(dialog.visible, true);
        compare(headline.activeFocus, true, "the text keeps the focus");

        keyClick(Qt.Key_Right);
        verify(!headline.activeFocus, "Right moves the selection to a button");
        selectByDrag(headline);
        keyClick(Qt.Key_Left);
        verify(!headline.activeFocus, "and so does Left");
        compare(dialog.otherClicks + dialog.cancelClicks + dialog.okClicks, 0, "the arrows press nothing");

        // With a modifier the keys are not the dialog's.
        selectByDrag(headline);
        keyClick(Qt.Key_Right, Qt.ShiftModifier);
        compare(headline.activeFocus, true, "Shift+Right leaves the selection to the text");
        keyClick(Qt.Key_Return, Qt.ControlModifier);
        compare(dialog.otherClicks + dialog.cancelClicks + dialog.okClicks, 0, "Ctrl+Return presses nothing");
    }

    // A plain click on text when the control that had the keyboard can no
    // longer take it, and the default cannot be pressed: no other button
    // becomes the default, and Return presses nothing.
    Component {
        id: bodyFieldComponent
        SeabassDialog {
            title: "Not ready"
            headline: "A headline with enough words in it to be selected by the mouse."
            property bool okEnabled: true
            property int okClicks: 0
            property int otherClicks: 0
            property int cancelClicks: 0
            TextField { objectName: "bodyField"; width: 200 }
            footer: DialogButtonBox {
                Button { objectName: "ok"; text: "OK"; highlighted: true; enabled: okEnabled; onClicked: ++okClicks }
                Button { objectName: "other"; text: "Other"; onClicked: ++otherClicks }
                Button { objectName: "cancel"; text: "Cancel"; onClicked: ++cancelClicks }
            }
        }
    }

    function test_aPlainClickDoesNotMakeAnotherButtonTheDefault_data() {
        return [
            { tag: "disabled", gone: (field) => { field.enabled = false; } },
            { tag: "hidden", gone: (field) => { field.visible = false; } },
        ];
    }

    function test_aPlainClickDoesNotMakeAnotherButtonTheDefault(row) {
        const dialog = createTemporaryObject(bodyFieldComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        const cancel = findChild(dialog.footer, "cancel");
        const other = findChild(dialog.footer, "other");
        const field = findChild(dialog, "bodyField");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");
        field.forceActiveFocus();
        compare(dialog.keyboardItem, field, "the field is where the keyboard was");
        dialog.okEnabled = false;
        row.gone(field);
        verify(waitForPolish(window()));
        compare(dialog.keyboardItem, field, "and still the item remembered");
        verify(!(field.enabled && field.visible), "though it cannot take the keyboard");

        const headline = findChild(dialog, "messageLabel");
        mouseClick(headline, 4, headline.height / 2);
        compare(headline.selectedText, "", "a plain click selects nothing");
        compare(dialog.footerDefaultButton, ok, "OK is still the default");
        verify(!cancel.activeFocus && !other.activeFocus, "no other button took the focus");
        verify(!cancel.highlighted && !other.highlighted, "nor the highlight");
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Enter);
        compare(dialog.otherClicks + dialog.cancelClicks + dialog.okClicks, 0, "Return and Enter press nothing");
        compare(dialog.visible, true);

        // Enabled again, the default takes the keyboard back on a click.
        dialog.okEnabled = true;
        mouseClick(headline, 4, headline.height / 2);
        compare(ok.activeFocus, true, "the default has the focus again");
        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 1, "and Return presses it");
        compare(dialog.otherClicks + dialog.cancelClicks, 0);
    }

    // A footer button that had the keyboard is disabled, the default can
    // still be pressed: after a plain click on text Return presses the
    // default.
    function test_aPlainClickAfterAFooterButtonWentHandsTheDefaultTheKeyboard_data() {
        return [
            // A disabled button drops the focus to the box around the
            // buttons; a hidden one leaves the box, and by style keeps it,
            // unseen, or drops it there as well.
            { tag: "disabled", toTheFrame: true, gone: (button) => { button.enabled = false; } },
            { tag: "hidden", toTheFrame: false, gone: (button) => { button.visible = false; } },
        ];
    }

    function test_aPlainClickAfterAFooterButtonWentHandsTheDefaultTheKeyboard(row) {
        const dialog = createTemporaryObject(disabledDefaultComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        const other = findChild(dialog.footer, "other");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");
        other.forceActiveFocus();
        compare(dialog.footerDefaultButton, ok, "OK is the default while Other has the focus");
        row.gone(other);
        verify(waitForPolish(window()));
        if (row.toTheFrame) {
            tryVerify(() => dialog.isFooterFrame(window().activeFocusItem), 2000,
                      "the focus fell to the box around the buttons: " + window().activeFocusItem);
        } else {
            const at = window().activeFocusItem;
            verify(at === other || dialog.isFooterFrame(at), "no other button has the focus: " + at);
        }
        compare(dialog.keyboardItem, other, "which is not remembered in the button's place");

        const headline = findChild(dialog, "messageLabel");
        mouseClick(headline, 4, headline.height / 2);
        compare(headline.selectedText, "", "a plain click selects nothing");
        compare(ok.activeFocus, true, "the default has the focus");
        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 1, "Return presses the default");
        compare(dialog.otherClicks + dialog.cancelClicks, 0);
    }

    // A plain click on the headline while a button has the focus: the
    // button has it again, and Return presses it.
    function test_aPlainClickOnTextLeavesTheKeyboardWithTheButton() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const ok = findChild(dialog.footer, "ok");
        const cancel = findChild(dialog.footer, "cancel");
        tryCompare(ok, "activeFocus", true, 5000, "the default button has the focus on opening");
        keyClick(Qt.Key_Right);
        compare(cancel.activeFocus, true, "Right selects Cancel");

        const headline = findChild(dialog, "messageLabel");
        mouseClick(headline, 4, headline.height / 2);
        compare(headline.selectedText, "", "a plain click selects nothing");
        compare(cancel.activeFocus, true, "Cancel has the focus again");

        // A selection keeps the focus; a plain click after it clears the
        // selection and hands the focus back.
        selectByDrag(headline);
        mouseClick(headline, 4, headline.height / 2);
        compare(headline.selectedText, "", "the plain click clears the selection");
        compare(cancel.activeFocus, true, "and Cancel has the focus again");

        keyClick(Qt.Key_Return);
        compare(dialog.okClicks, 0);
        tryCompare(dialog, "visible", false, 5000, "Return presses Cancel");
    }

    // Text selected with the mouse keeps the focus, and Ctrl+C copies
    // what is selected.
    TextField {
        id: pasteTarget
        x: 0
        y: 0
        width: 10
        height: 10
    }

    function test_aSelectionKeepsTheFocusAndCopies() {
        const dialog = createTemporaryObject(dialogComponent, corner);
        openSettled(dialog);
        const headline = findChild(dialog, "messageLabel");
        selectByDrag(headline);
        const selected = headline.selectedText;
        keyClick("c", Qt.ControlModifier);
        compare(headline.activeFocus, true, "the text keeps the focus");
        compare(headline.selectedText, selected, "and its selection");
        pasteTarget.text = "";
        pasteTarget.paste();
        compare(pasteTarget.text, selected, "Ctrl+C copied what was selected");
        compare(dialog.okClicks, 0);
    }

    // A dialog that declares an onOpened and an onAboutToShow of its own
    // still gets SeabassDialog's: the last button takes the focus when no
    // button is marked as the default, and a moved dialog opens centred.
    Component {
        id: ownHandlersComponent
        SeabassDialog {
            title: "Own handlers"
            headline: "A dialog that answers its own opened and aboutToShow."
            property int ownOpened: 0
            property int ownAboutToShow: 0
            onOpened: ++ownOpened
            onAboutToShow: ++ownAboutToShow
            footer: DialogButtonBox {
                Button { objectName: "proceed"; text: "Proceed" }
                Button { objectName: "cancel"; text: "Cancel" }
            }
        }
    }

    function test_ownHandlersKeepTheBaseHandlers() {
        const dialog = createTemporaryObject(ownHandlersComponent, corner);
        openSettled(dialog);
        compare(dialog.ownOpened, 1, "the dialog's own onOpened ran");
        compare(dialog.ownAboutToShow, 1, "and its own onAboutToShow");
        const cancel = findChild(dialog.footer, "cancel");
        tryCompare(cancel, "activeFocus", true, 5000, "SeabassDialog's onOpened focused the last button");
        compare(dialog.footerDefaultButton, cancel, "and made it the default");

        dragFrom(dialog.header, 20, dialog.header.height / 2, 100, 50);
        verify(waitForPolish(window()));
        verify(dialog.movedByHand, "moved");
        dialog.close();
        tryCompare(dialog, "visible", false);
        openSettled(dialog);
        verifyCentred(dialog, "SeabassDialog's onAboutToShow centred it again");

        // TypedConfirmDialog declares both as well: its own onOpened puts
        // the focus in the typed field, and SeabassDialog's still runs and
        // marks Cancel the default without taking the focus from the field.
        const typed = createTemporaryObject(typedConfirmComponent, corner);
        openSettled(typed);
        const typedField = findChild(typed, "confirmField");
        const typedCancel = footerButton(typed, "Cancel");
        tryCompare(typedField, "activeFocus", true, 5000, "a typed confirmation focuses its field on opening");
        compare(typed.footerDefaultButton, typedCancel, "and Cancel is its default all the same");
    }

    // The arrows leave the default on another button; the next opening
    // starts from the dialog's own default again, declared or not.
    function test_everyOpeningStartsFromTheDialogsOwnDefault() {
        const declared = createTemporaryObject(dialogComponent, corner);
        openSettled(declared);
        const ok = findChild(declared.footer, "ok");
        const cancel = findChild(declared.footer, "cancel");
        tryCompare(ok, "activeFocus", true, 5000, "the declared default has the focus on opening");
        keyClick(Qt.Key_Right);
        compare(declared.footerDefaultButton, cancel, "Right moves the default to Cancel");
        declared.close();
        tryCompare(declared, "visible", false);
        openSettled(declared);
        tryCompare(ok, "activeFocus", true, 5000, "OK has the focus on the second opening");
        compare(declared.footerDefaultButton, ok, "and is the default again");
        compare(cancel.highlighted, false);
        declared.close();
        tryCompare(declared, "visible", false);

        const plain = createTemporaryObject(ownHandlersComponent, corner);
        openSettled(plain);
        const proceed = findChild(plain.footer, "proceed");
        const last = findChild(plain.footer, "cancel");
        tryCompare(last, "activeFocus", true, 5000, "with no default declared the last button has the focus");
        keyClick(Qt.Key_Left);
        compare(plain.footerDefaultButton, proceed, "Left moves the default to Proceed");
        plain.close();
        tryCompare(plain, "visible", false);
        openSettled(plain);
        tryCompare(last, "activeFocus", true, 5000, "the last button has the focus on the second opening");
        compare(plain.footerDefaultButton, last, "and is the default, not Proceed");
        compare(proceed.highlighted, false);
    }
}
