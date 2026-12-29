// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The window's one message card on its own (#546): where it stands in
// windows of several sizes, over the bars at the foot or none, its three
// kinds, its two lines, its time and the time line, which message waits
// for which, and that it stays clear of progress and of the pointer
// outside it.
TestCase {
    id: testCase
    name: "ToastHost"
    width: 1100
    height: 720
    visible: true
    when: windowShown

    Component {
        id: hostComponent
        ToastHost {}
    }

    Component {
        id: areaComponent
        Rectangle { color: "transparent" }
    }

    Component {
        id: underComponent
        MouseArea {
            property int clicks: 0
            onClicked: ++clicks
        }
    }

    Component {
        id: buttonComponent
        Button {
            property int clicks: 0
            text: "Row"
            onClicked: ++clicks
        }
    }

    Component {
        id: tapUnderComponent
        Item {
            property int taps: 0
            TapHandler { onTapped: ++parent.taps }
        }
    }

    Component {
        id: fieldComponent
        TextField { width: 200 }
    }

    Component {
        id: dialogComponent
        SeabassDialog {
            headline: "A question"
            standardButtons: Dialog.Ok
        }
    }

    Component {
        id: raisedPopupComponent
        Popup {
            id: raisedPopup
            x: 100
            y: 100
            width: 400
            height: 300
            modal: true
            dim: false
            readonly property Item savePlace: SavePlace { popup: raisedPopup }
        }
    }

    function makeHost(w, h, props) {
        const host = createTemporaryObject(hostComponent, testCase,
                                           Object.assign({width: w || testCase.width, height: h || testCase.height},
                                                         props || {}));
        verify(host !== null);
        return host;
    }

    function cleanup() {
        OpenWaveform.editor = null;
        mouseMove(testCase, 1, 1);
    }

    // The card's edges in the host's coordinates.
    function edges(host) {
        const card = host.cardItem;
        const p = card.mapToItem(host, 0, 0);
        return {left: p.x, top: p.y, right: p.x + card.width, bottom: p.y + card.height, width: card.width,
                height: card.height};
    }

    function settled(host) {
        tryCompare(host.cardItem, "opacity", 1, 3000);
        waitForPolish(host.cardItem);
        tryVerify(() => Math.abs(host.cardItem.y - Theme.snap(host.cardItem.at.y)) < 0.5, 3000, "the card has stopped");
    }

    function test_whereItStands_data() {
        const rows = [];
        for (const size of [[1100, 720], [800, 600], [360, 480]]) {
            for (const bars of [0, 64, 150]) {
                rows.push({tag: size[0] + "x" + size[1] + " bars " + bars, w: size[0], h: size[1], bars: bars});
            }
        }
        return rows;
    }

    // Lower right of the window: 20 px from its right edge and 20 px above
    // whatever is at its foot (the bars) or the window's bottom; 380 wide,
    // narrower only where the window is.
    function test_whereItStands(data) {
        const host = makeHost(data.w, data.h, {bottomEdge: data.h - data.bars});
        host.say("3 tracks changed");
        settled(host);
        const e = edges(host);
        const margin = Theme.scaled(20);
        compare(e.width, Math.min(Theme.scaled(380), data.w - 2 * margin), "the card's width");
        verify(Math.abs(e.right - (data.w - margin)) <= 1, "right edge " + e.right + ", wanted " + (data.w - margin));
        verify(Math.abs(e.bottom - (data.h - data.bars - margin)) <= 1,
               "bottom edge " + e.bottom + ", wanted " + (data.h - data.bars - margin));
        verify(e.left >= margin - 1, "inside the window on the left: " + e.left);
    }

    // A long text wraps inside the card and makes it taller, never wider.
    function test_aLongTextWrapsAndTheCardGrows() {
        const host = makeHost(360, 480);
        host.say("Short");
        settled(host);
        const before = edges(host);
        host.say("Short", {title: "Seabass stays open",
                           line: "Everything was already saved when you pressed Cancel, and a line long enough to wrap twice."});
        waitForPolish(host.cardItem);
        tryVerify(() => edges(host).height > before.height, 3000, "taller: " + edges(host).height);
        compare(edges(host).width, before.width, "as wide as before");
        const line = findChild(host.cardItem, "toastLine");
        verify(line.lineCount > 1, "the second line wraps: " + line.lineCount);
        compare(line.truncated, false);
        // The card glides up as it grows: give it the time to get there.
        tryVerify(() => Math.abs(edges(host).bottom - (480 - Theme.scaled(20))) <= 1, 3000,
                  "and still stands on its place: bottom " + edges(host).bottom);
    }

    // A taller message taking over from a shorter one (what is up gives
    // way, here at once) grows the card upwards: its bottom stays on its
    // line the whole time, and never dips past it while the card finds its
    // new place, nor comes up from below again.
    function test_aTallerMessageGrowsUpwardsInPlace() {
        const host = makeHost(1000, 700, {giveWayAfter: 0});
        host.say("3 tracks changed");
        settled(host);
        const line = 700 - Theme.scaled(20);
        compare(edges(host).bottom, line, "the short card on its line");
        const before = edges(host).height;
        host.say("2 more were left alone. Their track details show what the stick has now, and what is staged again.",
                 {kind: "warning"});
        let worst = edges(host).bottom;
        for (let i = 0; i < 30; ++i) {
            wait(16);
            worst = Math.max(worst, edges(host).bottom);
        }
        // Against the short card: how much of a scaled length three lines are
        // depends on the font.
        verify(findChild(host.cardItem, "toastTitle").lineCount > 1 && edges(host).height > before,
               "the warning wraps, and the card grew: " + edges(host).height + " after " + before);
        verify(worst <= line + 1, "its bottom never went past its line: " + worst + ", line " + line);
        compare(edges(host).bottom, line, "and stands on it");
    }

    // And a shorter one after a taller one shrinks it downwards to its
    // line: the bottom never leaves it, in either direction.
    function test_aShorterMessageShrinksInPlace() {
        const host = makeHost(1000, 700, {giveWayAfter: 0});
        const line = 700 - Theme.scaled(20);
        host.say("USB Stick WS_NEW is back. Your staged changes are still there, and the list shows what is staged.",
                 {kind: "info"});
        settled(host);
        const tall = edges(host).height;
        compare(edges(host).bottom, line, "the tall card on its line");
        host.say("The track stopped.", {kind: "warning"});
        let low = edges(host).bottom;
        let high = low;
        for (let i = 0; i < 30; ++i) {
            wait(16);
            low = Math.min(low, edges(host).bottom);
            high = Math.max(high, edges(host).bottom);
        }
        verify(edges(host).height < tall, "the card got shorter: " + edges(host).height + " after " + tall);
        verify(low >= line - 1 && high <= line + 1, "its bottom stayed on its line: " + low + " to " + high + ", line " + line);
        compare(edges(host).bottom, line, "and stands on it");
    }

    function test_kinds_data() {
        return [
            {tag: "done", kind: "done", icon: "thumbs-up", mark: Theme.good},
            {tag: "warning", kind: "warning", icon: "dialog-warning", mark: Theme.warnIcon},
            {tag: "info", kind: "info", icon: "dialog-information", mark: Theme.accent},
            {tag: "none given", kind: undefined, icon: "thumbs-up", mark: Theme.good},
        ];
    }

    // Three kinds, one card: the circle's colour, its icon and the time
    // line's colour change, nothing else.
    function test_kinds(data) {
        const host = makeHost();
        host.say("Something", data.kind === undefined ? {} : {kind: data.kind});
        compare(host.kind, data.kind === undefined ? "done" : data.kind);
        const icon = findChild(host.cardItem, "toastIcon");
        compare(icon.iconName, data.icon);
        verify(icon.source.toString().indexOf(data.icon + ".svg") > 0, String(icon.source));
        compare(icon.color, Theme.accentInk);
        compare(findChild(host.cardItem, "toastMark").color, data.mark);
        compare(findChild(host.cardItem, "toastTimeLine").color, data.mark);
        compare(findChild(host.cardItem, "toastGround").color, Theme.toastGround);
        compare(findChild(host.cardItem, "toastGround").border.color, Theme.toastBorder);
    }

    // The title alone, or a title over a second line; "Saved to <stick>"
    // only where the stick is named for certain, and only for a done.
    function test_titleAndSecondLine() {
        const named = {};
        const host = makeHost(0, 0, {stickNameFor: path => named[path] || ""});
        const title = findChild(host.cardItem, "toastTitle");
        const line = findChild(host.cardItem, "toastLine");

        host.clear();
        host.say("6 settings saved");
        compare(title.text, "6 settings saved");
        compare(line.text, "");
        compare(line.visible, false);
        compare(host.cardItem.Accessible.name, "6 settings saved");

        host.clear();
        host.say("3 tracks changed", {title: "Saved to WS_NEW"});
        compare(title.text, "Saved to WS_NEW");
        compare(line.text, "3 tracks changed");
        compare(host.cardItem.Accessible.name, "Saved to WS_NEW\n3 tracks changed", "a screen reader hears both");

        named["/media/WS_NEW/PIONEER"] = "WS_NEW";
        host.clear();
        host.say("3 tracks changed", {savedTo: "/media/WS_NEW/PIONEER"});
        compare(title.text, "Saved to WS_NEW");
        compare(line.text, "3 tracks changed");

        host.clear();
        host.say("3 tracks changed", {savedTo: "/home/dj/Music/PIONEER"});
        compare(title.text, "3 tracks changed", "no stick named: the text is the title");
        compare(line.text, "");

        host.clear();
        host.say("Not played.", {kind: "warning", savedTo: "/media/WS_NEW/PIONEER"});
        compare(title.text, "Not played.", "only a done says Saved");
    }

    // 6 s, a warning 10 s, a long text longer by 60 ms a character, up to
    // 20 s.
    function test_howLongItStays() {
        const host = makeHost();
        host.say("3 tracks changed");
        compare(host.duration, 6000);
        host.dismiss();
        host.say("Not played.", {kind: "warning"});
        compare(host.duration, 10000);
        host.dismiss();
        host.say("USB Stick WS is back.", {kind: "info"});
        compare(host.duration, 6000);
        const longText = "x".repeat(150);
        host.dismiss();
        host.say(longText);
        compare(host.duration, 9000, "150 characters");
        host.dismiss();
        host.say("x".repeat(200), {kind: "warning"});
        compare(host.duration, 12000, "a long warning");
        host.dismiss();
        host.say("x".repeat(1000), {kind: "warning"});
        compare(host.duration, 20000, "never past 20 s");
    }

    // One queue (#546): warnings first, then in the order said. Nothing
    // pushes the card up away at once, and nothing is in line twice.
    function test_whatWaitsForWhat() {
        const host = makeHost(0, 0, {giveWayAfter: 600000});
        const titles = () => host.queue.map((m) => m.title);
        host.say("first done");
        host.say("second done");
        compare(host.title, "first done", "a done does not push a done away");
        compare(titles(), ["second done"], "it waits");
        compare(host.waiting.title, "second done");
        host.say("second done");
        compare(titles(), ["second done"], "what waits is not in line twice");

        host.say("The track stopped.", {kind: "warning"});
        compare(host.title, "first done", "nor does a warning push it away");
        compare(titles(), ["The track stopped.", "second done"], "a warning goes first in line");
        host.say("Not played.", {kind: "warning"});
        compare(titles(), ["The track stopped.", "Not played.", "second done"], "warnings in the order said");
        host.say("USB Stick WS is back.", {kind: "info"});
        compare(titles(), ["The track stopped.", "Not played.", "second done", "USB Stick WS is back."]);
        host.say("Not played.", {kind: "warning"});
        compare(titles().length, 4, "a waiting warning is not in line twice either");

        const shown = [];
        while (host.showing) {
            host.dismiss();
            if (host.showing) {
                shown.push(host.kind + ": " + host.title);
            }
        }
        compare(shown, ["warning: The track stopped.", "warning: Not played.", "done: second done",
                        "info: USB Stick WS is back."], "each in its turn");
        compare(host.waiting, null);
        compare(host.queue.length, 0);

        // A warning that is up does not let a second one push it away.
        host.say("The track stopped.", {kind: "warning"});
        host.say("Not played.", {kind: "warning"});
        compare(host.title, "The track stopped.", "a warning keeps its place");
        compare(titles(), ["Not played."]);
    }

    // A done or an info gives way after 3 s when another waits; a warning
    // keeps its own time. Nothing waiting, a done keeps its own time too.
    function test_aDoneGivesWayWhenAnotherWaits() {
        compare(makeHost().giveWayAfter, 3000, "3 s");
        const host = makeHost(0, 0, {doneDuration: 600000, warningDuration: 1500, perCharacter: 0, giveWayAfter: 400});
        host.say("3 tracks changed");
        wait(800);
        compare(host.title, "3 tracks changed", "nothing waits: it stays");
        host.say("Not played.", {kind: "warning"});
        tryCompare(host, "title", "Not played.", 2000, "past its 3 s, it gives way at once");
        host.say("6 settings saved");
        wait(800);
        compare(host.title, "Not played.", "a warning keeps its time though another waits");
        tryCompare(host, "title", "6 settings saved", 3000, "and gives way when it is up");
        host.say("USB Stick WS is back.", {kind: "info"});
        verify(host.title === "6 settings saved", "it is up its 3 s first");
        tryCompare(host, "title", "USB Stick WS is back.", 3000, "then gives way");
    }

    // A modal dialog over the window holds the card's time: it stays until
    // the dialog has gone and runs on then.
    function test_aModalDialogHoldsIt() {
        const host = makeHost(0, 0, {doneDuration: 600, perCharacter: 0});
        host.say("3 tracks changed");
        settled(host);
        const dialog = createTemporaryObject(dialogComponent, testCase);
        dialog.open();
        tryCompare(dialog, "opened", true);
        const left = findChild(host.cardItem, "toastTimeLine").width;
        wait(1200);
        compare(host.showing, true, "held while the dialog is up");
        verify(findChild(host.cardItem, "toastTimeLine").width >= left - 1, "its time stopped");
        dialog.close();
        tryCompare(dialog, "visible", false);
        tryCompare(host, "showing", false, 3000, "and runs on once it has gone");
    }

    // What waits shows once the warning's own time is up, too.
    function test_whatWaitedShowsWhenTheWarningsTimeIsUp() {
        const host = makeHost(0, 0, {warningDuration: 300, doneDuration: 300, perCharacter: 0});
        host.say("Not played.", {kind: "warning"});
        host.say("3 tracks changed");
        tryCompare(host, "title", "3 tracks changed", 5000);
        compare(host.kind, "done");
        tryCompare(host, "showing", false, 5000);
    }

    // The time left is a line along the bottom edge that runs down, and the
    // card goes when it has.
    function test_theTimeLineRunsDown() {
        const host = makeHost(0, 0, {doneDuration: 1500, perCharacter: 0});
        const timeLine = findChild(host.cardItem, "toastTimeLine");
        host.say("3 tracks changed");
        // Read before a frame passes: on a busy machine the fade in alone
        // can take a good part of the time.
        const full = timeLine.width;
        verify(full > host.cardItem.width * 0.8, "it starts all along the edge: " + full);
        verify(Math.abs(timeLine.y + timeLine.height - (host.cardItem.height - 1)) <= 0.5, "along the bottom edge");
        tryVerify(() => timeLine.width < full * 0.7, 3000, "it runs down");
        tryCompare(host, "showing", false, 5000);
        tryCompare(host.cardItem, "visible", false, 3000, "faded out");
        host.say("again");
        compare(timeLine.width, full, "a new message starts it over");
    }

    function test_thePointerOnItHoldsIt() {
        const host = makeHost(0, 0, {doneDuration: 500, perCharacter: 0});
        host.say("held");
        settled(host);
        const e = edges(host);
        mouseMove(host, e.left + 20, e.top + e.height / 2);
        tryCompare(host, "held", true);
        const left = findChild(host.cardItem, "toastTimeLine").width;
        wait(900);
        compare(host.showing, true, "held while hovered");
        compare(findChild(host.cardItem, "toastTimeLine").width, left, "the time line stopped with it");
        mouseMove(testCase, 2, 2);
        tryCompare(host, "held", false);
        tryCompare(host, "showing", false, 3000, "gone once the pointer left");
    }

    function test_aClickOrItsCloseButtonSendsItAway() {
        const host = makeHost();
        let dismissed = 0;
        host.dismissed.connect(() => { ++dismissed; });
        host.say("saved");
        settled(host);
        const e = edges(host);
        mouseClick(host, e.left + 20, e.top + e.height / 2);
        compare(host.showing, false, "a click on it");
        compare(dismissed, 1);
        host.dismiss();
        compare(dismissed, 1, "dismissing what is gone says nothing");

        host.say("saved again");
        settled(host);
        const close = findChild(host.cardItem, "toastCloseButton");
        verify(close.visible && close.width > 0);
        mouseClick(close);
        compare(host.showing, false, "its close button");
        compare(dismissed, 2);
    }

    // A click on the card is the card's: what lies under it, a list row or
    // a button, never hears it (the page's ConfirmationToast was a Pane).
    function test_aClickOnTheCardStaysOnTheCard() {
        const under = createTemporaryObject(underComponent, testCase, {width: testCase.width, height: testCase.height});
        const host = makeHost();
        host.say("3 tracks changed");
        settled(host);
        const e = edges(host);
        // An empty part of a list that clears the selection (ScanPage).
        const tapUnder = createTemporaryObject(tapUnderComponent, testCase,
                                               {x: e.left, y: e.top, width: e.width, height: e.height});
        const button = createTemporaryObject(buttonComponent, testCase,
                                             {x: e.left, y: e.top, width: e.width, height: e.height});
        host.z = 1;
        mouseClick(testCase, e.left + e.width / 2, e.top + e.height / 2);
        compare(host.showing, false, "the card went");
        compare(tapUnder.taps, 0, "a tap handler under it heard nothing");
        compare(button.clicks, 0, "the button under it heard nothing");
        compare(under.clicks, 0, "nor did the page");
        tryCompare(host.cardItem, "visible", false, 3000, "faded out");
        mouseClick(testCase, e.left + e.width / 2, e.top + e.height / 2);
        compare(button.clicks, 1, "with the card gone, the button takes it");
    }

    // The close button does not take the focus from a text field, and the
    // keyboard on it holds the card as the pointer does.
    function test_theCloseButtonAndTheFocus() {
        const field = createTemporaryObject(fieldComponent, testCase, {x: 10, y: 10});
        field.forceActiveFocus();
        const host = makeHost(0, 0, {doneDuration: 600, perCharacter: 0});
        host.say("3 tracks changed");
        settled(host);
        const close = findChild(host.cardItem, "toastCloseButton");
        compare(close.focusPolicy, Qt.TabFocus);
        mouseClick(close);
        compare(host.showing, false);
        verify(field.activeFocus, "the field kept the focus");
        host.say("6 settings saved");
        settled(host);
        close.forceActiveFocus(Qt.TabFocusReason);
        wait(1200);
        compare(host.showing, true, "held while the close button has the focus");
        keyClick(Qt.Key_Space);
        compare(host.showing, false, "and Space on it closes it");
        // The next one does not give the keyboard back to the X, and so
        // is not held by it.
        host.say("2 tracks changed");
        settled(host);
        verify(!close.activeFocus, "the close button did not take the focus back");
        tryCompare(host, "showing", false, 3000, "and its time ran");
    }

    // A resting pointer holds what is up: it does not give way under it,
    // and a click then closes what was read. It gives way once the
    // pointer has left.
    function test_thePointerHoldsItAgainstWhatWaits() {
        const host = makeHost(0, 0, {doneDuration: 600000, perCharacter: 0, giveWayAfter: 200});
        host.say("3 tracks changed");
        settled(host);
        const e = edges(host);
        mouseMove(host, e.left + 20, e.top + e.height / 2);
        tryCompare(host, "held", true);
        wait(400);
        host.say("6 settings saved");
        wait(400);
        compare(host.title, "3 tracks changed", "it stays under the pointer");
        mouseMove(testCase, 2, 2);
        tryCompare(host, "held", false);
        tryCompare(host, "title", "6 settings saved", 2000, "and gives way once the pointer left");
    }

    // A text said again goes to the end of the queue, so the last word is
    // the last said: a save said again after an undo is not lost.
    function test_aTextSaidAgainGoesToTheEnd() {
        const host = makeHost(0, 0, {giveWayAfter: 600000});
        const titles = () => host.queue.map((m) => m.title);
        host.say("first done");
        host.say("Saved to X: 1 track changed");
        host.say("Changes undone.");
        host.say("Saved to X: 1 track changed");
        compare(titles(), ["Changes undone.", "Saved to X: 1 track changed"], "moved to the end, not dropped");
        host.say("first done");
        compare(titles(), ["Changes undone.", "Saved to X: 1 track changed", "first done"],
                "what is up and said again comes again at the end");
        host.say("Not played.", {kind: "warning"});
        host.say("The track stopped.", {kind: "warning"});
        host.say("Not played.", {kind: "warning"});
        compare(titles(), ["The track stopped.", "Not played.", "Changes undone.", "Saved to X: 1 track changed",
                           "first done"], "a warning to the end of the warnings");
    }

    // The second click of a double click on the card, while it fades, is
    // the card's too: not the row's under it.
    function test_aDoubleClickStaysOnTheCard() {
        const host = makeHost();
        host.say("3 tracks changed");
        settled(host);
        const e = edges(host);
        const button = createTemporaryObject(buttonComponent, testCase,
                                             {x: e.left, y: e.top, width: e.width, height: e.height});
        host.z = 1;
        mouseClick(testCase, e.left + e.width / 2, e.top + e.height / 2);
        compare(host.showing, false);
        verify(host.cardItem.visible, "it is fading");
        mouseClick(testCase, e.left + e.width / 2, e.top + e.height / 2);
        compare(button.clicks, 0, "the row under it heard nothing");
        tryCompare(host.cardItem, "visible", false, 3000);
        mouseClick(testCase, e.left + e.width / 2, e.top + e.height / 2);
        compare(button.clicks, 1, "once it has gone, the row hears it");
    }

    // A message said with a tag goes with forget(tag), up or waiting.
    function test_forgetATag() {
        const host = makeHost(0, 0, {giveWayAfter: 600000});
        host.say("USB Stick WS is back. Your staged changes are still there.", {kind: "info", tag: "stickBack"});
        host.say("3 tracks changed");
        host.forget("stickBack");
        compare(host.title, "3 tracks changed", "the one up went, the next came");
        host.say("USB Stick WS is back. Your staged changes are still there.", {kind: "info", tag: "stickBack"});
        compare(host.queue.length, 1);
        host.forget("stickBack");
        compare(host.queue.length, 0, "and a waiting one");
        host.forget("stickBack");
        compare(host.title, "3 tracks changed", "nothing else goes");
    }

    // A screen reader hears the whole of it, and finds nothing while it
    // is not up.
    function test_itIsAnAlert() {
        const host = makeHost();
        compare(host.cardItem.Accessible.role, Accessible.AlertMessage);
        compare(host.cardItem.Accessible.ignored, true);
        host.say("Plug it in, then press Open Sync again.", {kind: "warning", title: "WS is not connected"});
        compare(host.cardItem.Accessible.name, "WS is not connected\nPlug it in, then press Open Sync again.");
        compare(host.cardItem.Accessible.ignored, false);
    }

    // A bar that comes or goes under a card that is up moves it with it.
    function test_itMovesWithTheBars() {
        const host = makeHost(900, 600, {bottomEdge: 600});
        host.say("3 tracks changed");
        settled(host);
        verify(Math.abs(edges(host).bottom - (600 - Theme.scaled(20))) <= 1);
        host.bottomEdge = 600 - 120;
        tryVerify(() => Math.abs(edges(host).bottom - (480 - Theme.scaled(20))) <= 1, 3000,
                  "up over the bar: " + edges(host).bottom);
        host.bottomEdge = 600;
        tryVerify(() => Math.abs(edges(host).bottom - (600 - Theme.scaled(20))) <= 1, 3000,
                  "down again once it went: " + edges(host).bottom);
    }

    // Never over an operation's progress (#122): it steps above the area
    // its place would cover.
    function test_itStaysClearOfProgress() {
        const host = makeHost(900, 600);
        host.say("3 tracks changed");
        settled(host);
        const before = edges(host);
        const area = createTemporaryObject(areaComponent, testCase,
                                           {x: 400, y: before.top - 10, width: 500, height: 40});
        ProgressAreas.add(area);
        try {
            tryVerify(() => edges(host).bottom <= area.y || edges(host).top >= area.y + area.height, 3000,
                      "clear of the bar: card " + edges(host).top + "-" + edges(host).bottom
                      + ", bar " + area.y + "-" + (area.y + area.height));
            verify(edges(host).bottom <= area.y, "above it, as there is no room below");
            compare(edges(host).right, before.right, "still at the right");
        } finally {
            ProgressAreas.remove(area);
        }
        tryVerify(() => Math.abs(edges(host).top - before.top) <= 1, 3000, "back in its place once it has gone");
    }

    // A page's floating Save button stands in the same corner: the card
    // steps above the one that is up, so a click meant for Save is never
    // taken by the card, and goes back down when the button goes.
    function test_itStaysClearOfTheSaveButton() {
        const host = makeHost(900, 600);
        host.say("3 tracks changed");
        settled(host);
        const before = edges(host);
        // Where SaveOverlayButton sits: 24 px in from the corner.
        const save = createTemporaryObject(areaComponent, testCase,
                                           {x: 900 - 24 - 160, y: 600 - 24 - 48, width: 160, height: 48});
        ProgressAreas.addSaveButton(save);
        try {
            tryVerify(() => edges(host).bottom <= save.y, 3000,
                      "above the Save button: card " + edges(host).top + "-" + edges(host).bottom
                      + ", button " + save.y + "-" + (save.y + save.height));
            compare(edges(host).right, before.right, "still at the right");
            save.visible = false;
            tryVerify(() => Math.abs(edges(host).top - before.top) <= 1, 3000, "back down while it is not up");
            save.visible = true;
            tryVerify(() => edges(host).bottom <= save.y, 3000, "and up again with it");
        } finally {
            ProgressAreas.removeSaveButton(save);
        }
        tryVerify(() => Math.abs(edges(host).top - before.top) <= 1, 3000, "back in its place once it has gone");
    }

    // It takes nothing outside the card: a click beside it reaches the
    // page under it.
    function test_itTakesNoClickOutsideTheCard() {
        const under = createTemporaryObject(underComponent, testCase, {width: testCase.width, height: testCase.height});
        const host = makeHost();
        host.say("3 tracks changed");
        settled(host);
        mouseClick(testCase, 50, 50);
        compare(under.clicks, 1, "the page under it heard the click");
        compare(host.showing, true, "and the card stays");
        const e = edges(host);
        mouseClick(testCase, e.left - 30, e.top + e.height / 2);
        compare(under.clicks, 2, "right beside the card too");
    }

    // A popup that has the page's Save in it (#498) holds the card while it
    // is open, so a save made from it is seen above it; at the same place in
    // the window.
    function test_aPopupWithTheSaveInItHoldsTheCard() {
        const host = makeHost();
        host.say("3 tracks changed");
        settled(host);
        const before = host.cardItem.mapToItem(null, 0, 0);
        const popup = createTemporaryObject(raisedPopupComponent, testCase);
        popup.open();
        tryCompare(popup, "opened", true);
        OpenWaveform.editor = popup;
        tryCompare(host, "place", popup.savePlace);
        compare(host.cardItem.parent, popup.savePlace, "in the popup's layer");
        const at = host.cardItem.mapToItem(null, 0, 0);
        verify(Math.abs(at.x - before.x) <= 1 && Math.abs(at.y - before.y) <= 1,
               "at the same place: " + at.x + "," + at.y + " was " + before.x + "," + before.y);
        mouseClick(host.cardItem, 20, host.cardItem.height / 2);
        compare(host.showing, false, "and it takes its click above the modal popup");
        OpenWaveform.editor = null;
        tryCompare(host, "place", host);
        compare(host.cardItem.parent, host, "back in the window once the popup has gone");
    }

    // The popup closed as a user closes it, the card in it and up: the
    // card comes back into the window, up and at its place.
    function test_aPopupClosedWithTheCardInIt() {
        const host = makeHost(0, 0, {doneDuration: 600000});
        const popup = createTemporaryObject(raisedPopupComponent, testCase);
        // As the cue pad's popups do (CuePadPanel, CuePadBar).
        popup.aboutToShow.connect(() => { OpenWaveform.editor = popup; });
        popup.aboutToHide.connect(() => OpenWaveform.leave(popup));
        popup.open();
        tryCompare(popup, "opened", true);
        tryCompare(host, "place", popup.savePlace);
        host.say("3 tracks changed");
        settled(host);
        const before = host.cardItem.mapToItem(null, 0, 0);
        popup.close();
        tryCompare(popup, "visible", false);
        tryCompare(host, "place", host, 3000, "the card left the closed popup");
        compare(host.cardItem.parent, host);
        compare(host.showing, true, "still up");
        verify(host.cardItem.visible && host.cardItem.opacity === 1, "and seen");
        const at = host.cardItem.mapToItem(null, 0, 0);
        verify(Math.abs(at.x - before.x) <= 1 && Math.abs(at.y - before.y) <= 1,
               "at the same place: " + at.x + "," + at.y + " was " + before.x + "," + before.y);
        mouseClick(testCase, at.x + 20, at.y + host.cardItem.height / 2);
        compare(host.showing, false, "and takes its click in the window");
    }
}
