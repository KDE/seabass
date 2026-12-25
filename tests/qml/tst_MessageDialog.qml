// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The shared dialog frame and its ordinary-case preset, plus two of their
// users in EditSessionHost: the notice, on entering edit mode, that a large
// save may not fit on this stick, and the refusal of a save that did not.
TestCase {
    id: testCase
    name: "MessageDialog"
    width: 900
    height: 700
    visible: true
    when: windowShown

    readonly property real gb: 1073741824
    readonly property real mb: 1048576

    Component {
        id: messageComponent
        MessageDialog {}
    }

    Component {
        id: sessionComponent
        QtObject {
            property string libraryId: "EB9F-F032"
            property string stickLabel: "WHALESHARK"
            property bool dirty: false
            property bool writing: false
            property int pendingCount: 0
            property var pendingDescriptions: []
            property string editorOwner: ""
            // What LibraryEditSession reports after measuring the stick.
            property bool backupMayNotFit: false
            property real stickBytesFree: 0
            property real stickBytesCapacity: 0
            property real backupBytesWorstCase: 0
            property string writeLabel: ""
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            property string state: "idle"
            signal saveFinished(var summary)
            signal lockRefused(var holder)
            // Counted, so a test can tell which way a decline went.
            property int saveCalls: 0
            property int discardCalls: 0
            function save() { saveCalls += 1; }
            function discard() { discardCalls += 1; dirty = false; pendingCount = 0; }
        }
    }

    Component {
        id: registryComponent
        QtObject {
            property var session: null
            property bool quitAfterSave: false
            function openSession(id, label, rb, engine) { return session; }
            function closeSession(id) {}
            function removeLock(id) {}
        }
    }

    Component {
        id: hostComponent
        EditSessionHost { width: 800; height: 600 }
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        var children = item.children ? item.children : [];
        for (var i = 0; i < children.length; ++i) kids.push(children[i]);
        var resources = item.resources ? item.resources : [];
        for (var r = 0; r < resources.length; ++r) kids.push(resources[r]);
        for (var j = 0; j < kids.length; ++j) {
            var found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    // The space numbers now live on the session, and the decision is made
    // in C++ -- the host only displays it. So the fake session carries
    // both, exactly as LibraryEditSession does.
    function makeHost(props) {
        var session = createTemporaryObject(sessionComponent, testCase, props);
        var registry = createTemporaryObject(registryComponent, testCase, {session: session});
        var host = createTemporaryObject(hostComponent, testCase,
                                         {registry: registry, libraryId: "EB9F-F032",
                                          stickLabel: "WHALESHARK"});
        waitForRendering(host);
        return host;
    }

    // --- the frame --------------------------------------------------------

    function test_buttonsAreForcedToTheRight() {
        // Every Seabass dialog puts its buttons on the right, and the base
        // enforces it rather than trusting each footer to remember.
        var dialog = createTemporaryObject(messageComponent, testCase, {title: "x"});
        verify(dialog.footer !== null);
        compare(dialog.footer.alignment & Qt.AlignRight, Qt.AlignRight);
    }

    function test_frameAndTextShareOnePalette() {
        // The message is drawn in Theme colours, so the frame behind it
        // must be too. Left to the style, the frame followed the system
        // colour scheme while the text stayed Kelp's light grey: on a light
        // scheme the headline was all but invisible, and under Material
        // offscreen the body had no background at all and the text sat on
        // top of whatever the dialog covered.
        var dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "Delete This Backup?", headline: "It cannot be undone."});
        dialog.open();
        tryVerify(function() { return dialog.opened; });
        verify(dialog.background !== null);
        verify(Qt.colorEqual(dialog.background.color, Theme.surface), "the frame is Theme.surface");
        verify(dialog.header !== null);
        compare(dialog.header.text, "Delete This Backup?");
        verify(Qt.colorEqual(dialog.header.color, Theme.text), "the title is Theme.text");
        verify(Qt.colorEqual(findByObjectName(dialog, "messageLabel").color, Theme.text));
        verify(!dialog.footer.background || !dialog.footer.background.visible,
               "the button row draws no band of its own");
        dialog.close();
    }

    function test_severityPicksTheBadge_data() {
        return [
            {tag: "info", severity: SeabassDialog.Info, glyph: "i"},
            {tag: "warning", severity: SeabassDialog.Warning, glyph: "!"},
            {tag: "error", severity: SeabassDialog.Error, glyph: "✕"},
            {tag: "question", severity: SeabassDialog.Question, glyph: "?"},
        ];
    }

    function test_severityPicksTheBadge(data) {
        var dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "x", severity: data.severity});
        compare(dialog.severityGlyph, data.glyph);
        verify(findByObjectName(dialog, "severityBadge") !== null);
    }

    function test_destructiveMovesTheDefaultToCancel() {
        // Several of the dialogs this replaces had Delete on AcceptRole,
        // which made Return delete. The safe button takes the default.
        var dialog = createTemporaryObject(messageComponent, testCase, {
            title: "Delete This Backup?",
            headline: "This permanently deletes this one backup copy.",
            acceptText: "Delete",
            destructive: true
        });
        var accept = findByObjectName(dialog.footer, "acceptButton");
        var reject = findByObjectName(dialog.footer, "rejectButton");
        compare(accept.text, "Delete");
        compare(accept.highlighted, false);
        compare(reject.highlighted, true);

        // And it has to survive open(), which is when it matters -- the
        // value is assigned imperatively, so nothing re-establishes it.
        dialog.open();
        tryCompare(dialog, "opened", true);
        compare(accept.highlighted, false);
        compare(reject.highlighted, true);

        // And the other way round for an ordinary confirmation.
        var plain = createTemporaryObject(messageComponent, testCase, {title: "y"});
        compare(findByObjectName(plain.footer, "acceptButton").highlighted, true);
        compare(findByObjectName(plain.footer, "rejectButton").highlighted, false);
    }

    function test_destructiveStillAccepts() {
        // DialogButtonBox turns DestructiveRole into rejected(), so the
        // preset has to raise accepted() itself. Guard that it does.
        var dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "x", acceptText: "Delete", destructive: true});
        var spy = signalSpy.createObject(testCase, {target: dialog, signalName: "accepted"});
        dialog.open();
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog.footer, "acceptButton").clicked();
        compare(spy.count, 1);
    }

    // A second way to go ahead, beside the default: shown only when it has a
    // label, and it closes the dialog without counting as an accept.
    function test_alternateActionIsASecondWayForward() {
        var plain = createTemporaryObject(messageComponent, testCase, {title: "Stage?", acceptText: "Stage 3"});
        plain.open();
        tryCompare(plain, "opened", true);
        compare(findChild(plain, "alternateButton").visible, false, "no alternate without a label");
        plain.close();

        var dialog = createTemporaryObject(messageComponent, testCase, {
            title: "Stage?", acceptText: "Stage 3 Matching", alternateText: "Stage All 7 Selected"});
        var alternates = 0;
        var accepts = 0;
        dialog.alternateRequested.connect(function() { alternates++; });
        dialog.accepted.connect(function() { accepts++; });
        dialog.open();
        tryCompare(dialog, "opened", true);
        var alternate = findChild(dialog, "alternateButton");
        verify(alternate !== null && alternate.visible, "the alternate button must be shown");
        compare(alternate.text, "Stage All 7 Selected");
        mouseClick(alternate);
        compare(alternates, 1, "clicking it asks for the alternate");
        compare(accepts, 0, "and does not count as accepting");
        tryCompare(dialog, "visible", false);

        // The arrow keys walk all three buttons, the alternate included.
        //
        // Which button sits where is the STYLE's business, not ours:
        // DialogButtonBox lays its buttons out in the platform's own
        // order, so Breeze on a real display and the style behind the
        // offscreen platform disagree about what is to the right of the
        // default. Asserting a fixed order tested the style. What this
        // dialog owes is that the arrows reach every button, that the
        // highlight goes with the focus, and that going round comes back
        // -- all three true whatever order the buttons are in.
        dialog.open();
        tryCompare(dialog, "opened", true);
        const accept = findChild(dialog, "acceptButton");
        const reject = findChild(dialog, "rejectButton");
        const buttons = [accept, alternate, reject];
        const focused = function() {
            for (let i = 0; i < buttons.length; ++i) {
                if (buttons[i].activeFocus) {
                    return buttons[i];
                }
            }
            return null;
        };
        accept.forceActiveFocus();
        const seen = [];
        for (let step = 0; step < buttons.length; ++step) {
            const here = focused();
            verify(here !== null, "one of the three buttons always has the focus");
            verify(here.highlighted, "and the highlight is on it, so Return presses what is shown");
            verify(seen.indexOf(here) === -1, "each button is reached once before any is reached twice");
            seen.push(here);
            keyClick(Qt.Key_Right);
        }
        // Named, not counted: seen.length is 3 by construction after
        // three pushes, so it measured the loop rather than the dialog.
        verify(seen.indexOf(accept) >= 0 && seen.indexOf(alternate) >= 0 && seen.indexOf(reject) >= 0,
               "Right reaches all three, the alternate included");
        compare(focused(), accept, "and the fourth Right comes back to the start");
        keyClick(Qt.Key_Left);
        verify(focused() !== accept, "Left goes the other way");
        dialog.close();

        dialog.acceptEnabled = false;
        compare(findChild(dialog, "acceptButton").enabled, false, "the default can be switched off");
    }

    // A dialog whose own default is disabled at opening (CleanupPage's
    // confirmCleanupDialog while the search shows nothing selected) keeps
    // that default: Cancel is not made the default in its place, and once
    // the accept button can be pressed it is the default again.
    function test_aDisabledAcceptIsNotReplacedByCancel() {
        const dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "Stage?", acceptText: "Stage", acceptEnabled: false});
        const accept = findByObjectName(dialog.footer, "acceptButton");
        const reject = findByObjectName(dialog.footer, "rejectButton");
        compare(dialog.footerOwnDefault, accept, "the accept button is the dialog's own default");
        dialog.open();
        tryCompare(dialog, "opened", true);
        // The opening pick runs deferred (Qt.callLater in onOpened); run
        // it directly so the assertions do not race it.
        dialog.focusDefaultFooterButton();
        compare(dialog.footerDefaultButton, accept,
                "the own default stays the default while it cannot be pressed");
        compare(accept.highlighted, true);
        compare(reject.highlighted, false, "Cancel is not made the default in its place");
        dialog.acceptEnabled = true;
        compare(accept.enabled, true);
        compare(dialog.footerDefaultButton, accept, "and once it can be pressed it is the default again");
        compare(accept.highlighted, true);
        compare(reject.highlighted, false);
        dialog.close();
    }

    // The shared dialog is answered by Return, not only by clicking.
    //
    // The arrow keys were covered here and Return was not, which is how
    // three dialogs on the backup page came to ignore it unnoticed. These
    // press the key rather than calling accept()/reject(), so they fail
    // if the handling on the footer buttons is ever dropped.
    //
    // Waits for the HIGHLIGHTED button to hold focus, not for any button:
    // the default is focused by a Qt.callLater when the dialog opens, so
    // pressing as soon as something has focus measures the box's initial
    // focus instead of the dialog's answer. On a non-destructive dialog
    // the two coincide and the weaker wait passes for the wrong reason.
    function pressReturnOnDialog(dialog) {
        tryVerify(function() { return dialog.opened; });
        tryVerify(function() {
            var list = dialog.footerButtons();
            var target = null;
            for (var i = 0; i < list.length; ++i) {
                if (list[i].highlighted) {
                    target = list[i];
                }
            }
            if (target === null) {
                target = list.length > 0 ? list[list.length - 1] : null;
            }
            return target !== null && target.activeFocus;
        }, 5000, "the dialog must put focus on the button it is showing as the default");
        keyClick(Qt.Key_Return);
    }

    function test_returnTakesTheDefault() {
        var dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "Stage?", acceptText: "Stage 3"});
        var accepts = 0;
        dialog.accepted.connect(function() { accepts++; });
        dialog.open();
        pressReturnOnDialog(dialog);
        compare(accepts, 1, "Return must take the default");
    }

    // The case the default logic exists for. `destructive` moves the
    // default to Cancel, and until now nothing checked that Return went
    // with it -- only that the highlight did. A dialog that highlights
    // Cancel and deletes on Return is worse than one that never moved the
    // highlight at all.
    function test_returnOnADestructiveDialogRejects() {
        var dialog = createTemporaryObject(messageComponent, testCase, {
            title: "Delete This Backup?",
            headline: "This permanently deletes this one backup copy.",
            acceptText: "Delete",
            destructive: true
        });
        var accepts = 0;
        var rejects = 0;
        dialog.accepted.connect(function() { accepts++; });
        dialog.rejected.connect(function() { rejects++; });
        dialog.open();
        pressReturnOnDialog(dialog);
        compare(accepts, 0, "Return must not delete");
        compare(rejects, 1, "Return must take Cancel, the default a destructive dialog moves to");
    }

    function test_acknowledgementHidesCancel() {
        // Opened first: `visible` is inherited, so every button of a closed
        // dialog reports false and the assertion would pass for free.
        var dialog = createTemporaryObject(messageComponent, testCase,
                                           {title: "x", showReject: false});
        dialog.open();
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog.footer, "acceptButton").visible, true);
        compare(findByObjectName(dialog.footer, "rejectButton").visible, false);
    }

    // The buttons shown, from left to right.
    function shownButtons(dialog) {
        return ["acceptButton", "alternateButton", "rejectButton"]
            .map(name => findByObjectName(dialog.footer, name))
            .filter(button => button.visible)
            .sort((a, b) => a.mapToItem(dialog.footer, 0, 0).x - b.mapToItem(dialog.footer, 0, 0).x);
    }

    // The last button ends at the box's padding, and only the box's spacing
    // is between them: a hidden button leaves no gap, in any style.
    function checkNoGap(dialog, names, what) {
        // A button's coming or going is taken in on the next event.
        wait(0);
        waitForPolish(testCase.Window.window);
        const box = dialog.footer;
        const shown = shownButtons(dialog);
        compare(shown.map(button => button.objectName).sort(), names.slice().sort(), what + ": the buttons shown");
        compare(box.count, names.length, what + ": the box holds only those");
        const left = button => button.mapToItem(box, 0, 0).x;
        const last = shown[shown.length - 1];
        fuzzyCompare(left(last) + last.width, box.width - box.rightPadding, 1, what + ": the right edge");
        for (let i = 1; i < shown.length; ++i) {
            fuzzyCompare(left(shown[i]) - left(shown[i - 1]) - shown[i - 1].width, box.spacing, 1,
                         what + ": between the buttons");
        }
        return shown.map(button => button.objectName);
    }

    function test_aHiddenButtonLeavesNoGap() {
        // Taken out of the row, a button has no parent for a moment.
        failOnWarning(/TypeError/);
        const states = [
            {showReject: false, alternateText: "", names: ["acceptButton"]},
            {showReject: true, alternateText: "", names: ["acceptButton", "rejectButton"]},
            {showReject: false, alternateText: "Another Way", names: ["acceptButton", "alternateButton"]},
            {showReject: true, alternateText: "Another Way", names: ["acceptButton", "alternateButton", "rejectButton"]},
            {showReject: false, alternateText: "", names: ["acceptButton"]},
        ];
        // Changed while it is open, and again while it is closed.
        const changing = createTemporaryObject(messageComponent, testCase, {title: "x"});
        const orders = states.map(state => {
            const what = JSON.stringify(state);
            const dialog = createTemporaryObject(messageComponent, testCase,
                {title: "x", showReject: state.showReject, alternateText: state.alternateText});
            dialog.open();
            tryCompare(dialog, "opened", true);
            const order = checkNoGap(dialog, state.names, "opened so " + what);
            dialog.close();
            tryCompare(dialog, "visible", false);
            return order;
        });
        changing.open();
        tryCompare(changing, "opened", true);
        const accept = findByObjectName(changing.footer, "acceptButton");
        tryCompare(accept, "activeFocus", true);
        states.forEach((state, i) => {
            changing.showReject = state.showReject;
            changing.alternateText = state.alternateText;
            const order = checkNoGap(changing, state.names, "changed to " + JSON.stringify(state));
            compare(order, orders[i], "in the order of a dialog opened so");
            verify(accept.activeFocus, "the default keeps the keyboard");
            verify(accept.highlighted);
        });
        changing.close();
        tryCompare(changing, "visible", false);
        changing.showReject = true;
        changing.open();
        tryCompare(changing, "opened", true);
        checkNoGap(changing, ["acceptButton", "rejectButton"], "opened again");
        tryCompare(accept, "activeFocus", true);
        const reject = findByObjectName(changing.footer, "rejectButton");
        keyClick(Qt.Key_Right);
        tryCompare(reject, "activeFocus", true);
        verify(reject.highlighted && !accept.highlighted, "the keys reach the button that came back");
        let rejects = 0;
        changing.rejected.connect(() => { rejects++; });
        mouseClick(reject);
        tryCompare(changing, "visible", false);
        compare(rejects, 1, "and a click on it still cancels");
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }

    function test_screenshotEverySeverity() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var shots = [
            {name: "dialog-destructive", props: {
                severity: SeabassDialog.Warning, destructive: true,
                title: "Delete This Backup?",
                headline: "This permanently deletes this one backup copy.",
                detailText: "It never touches the stick's live data.",
                acceptText: "Delete"}},
            {name: "dialog-question", props: {
                severity: SeabassDialog.Question,
                title: "Stage all changes?",
                headline: "Copy cues to Engine from DeviceLibrary for 201 tracks.",
                detailText: "Nothing is written yet: Save writes them.",
                acceptText: "Stage All"}},
            {name: "dialog-error", props: {
                severity: SeabassDialog.Error, showReject: false,
                title: "Could not read the library",
                headline: "The database on WHALESHARK could not be opened.",
                detailText: "The stick may have been removed, or the file may be damaged."}},
            {name: "dialog-lowspace", make: () => {
                const made = makeHostInWindow({backupMayNotFit: true, stickBytesCapacity: 30 * testCase.gb,
                                               stickBytesFree: 300 * testCase.mb, backupBytesWorstCase: 812 * testCase.mb});
                return {item: made.win.contentItem, dialog: findByObjectName(made.host, "lowSpaceDialog")};
            }},
            {name: "dialog-noroom", make: () => {
                const made = makeHostInWindow({dirty: true, pendingCount: 12});
                made.session.saveFinished({noRoom: true, error: testCase.refusal, written: 0, total: 12});
                return {item: made.win.contentItem, dialog: findByObjectName(made.host, "noRoomDialog")};
            }}
        ];
        for (var i = 0; i < shots.length; ++i) {
            const shown = shots[i].make ? shots[i].make()
                : {item: testCase, dialog: createTemporaryObject(messageComponent, testCase, shots[i].props)};
            const dialog = shown.dialog;
            dialog.open();
            tryCompare(dialog, "opened", true);
            waitForRendering(shown.item);
            const image = grabImage(shown.item);
            image.save(screenshotDir + "/" + shots[i].name + ".png");
            dialog.close();
            tryCompare(dialog, "opened", false);
        }
    }

    // --- a stick with little room ------------------------------------------

    // A save's own words (stick_full.hpp).
    readonly property string refusal: "Not saved: there is not enough room on the stick. This save needs 3.1 MB free, "
        + "for its backup and to put everything back should a write fail, and 1.2 MB is free. Nothing was changed. "
        + "Make room on the stick, then save again."

    // The app's window: it opens Free Up Space over the page.
    Component {
        id: windowComponent
        Window {
            width: 900
            height: 700
            visible: true
            property var opened: []
            function openFreeUpSpace(label, rekordboxPath, enginePath) {
                opened = opened.concat([[label, rekordboxPath, enginePath]]);
            }
        }
    }
    function makeHostInWindow(sessionProps, hostProps) {
        const win = createTemporaryObject(windowComponent, testCase);
        const session = createTemporaryObject(sessionComponent, testCase, sessionProps);
        const registry = createTemporaryObject(registryComponent, testCase, {session: session});
        const host = hostComponent.createObject(win.contentItem, Object.assign(
            {registry: registry, libraryId: "EB9F-F032", stickLabel: "WHALESHARK", rekordboxPath: "/x/PIONEER",
             enginePath: "/x/Engine Library"}, hostProps ?? {}));
        waitForRendering(host);
        return {win: win, session: session, host: host};
    }
    function button(dialog, name) {
        return findByObjectName(dialog.footer, name);
    }
    readonly property var tight: ({
        backupMayNotFit: true,
        stickBytesCapacity: 30 * testCase.gb,
        stickBytesFree: 300 * testCase.mb,
        backupBytesWorstCase: 812 * testCase.mb
    })

    function test_silentWhenTheNumbersAreUnknown() {
        const host = makeHost({});
        compare(host.backupMayNotFit, false);
        compare(findByObjectName(host, "lowSpaceDialog").opened, false);
    }

    function test_silentWhenTheStickHasRoom() {
        const host = makeHost({
            backupMayNotFit: false,
            stickBytesCapacity: 30 * testCase.gb,
            stickBytesFree: 20 * testCase.gb,
            backupBytesWorstCase: 318 * testCase.mb
        });
        compare(findByObjectName(host, "lowSpaceDialog").opened, false);
    }

    // Said with both numbers, and what will happen; the way on is the
    // default, and it costs nothing.
    function test_saysThatALargeSaveMayNotFit() {
        const made = makeHostInWindow(testCase.tight);
        const dialog = findByObjectName(made.host, "lowSpaceDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Little room on WHALESHARK");
        verify(dialog.detailText.indexOf("812 MB") >= 0, "what a backup can take: " + dialog.detailText);
        verify(dialog.detailText.indexOf("300 MB free") >= 0, "what is free: " + dialog.detailText);
        verify(dialog.detailText.indexOf("your changes stay staged") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("this computer") < 0, "no backup is kept anywhere else: " + dialog.detailText);
        verify(!button(dialog, "rejectButton").visible, "nothing to decline");
        let left = false;
        made.host.requestLeave(() => { left = true; });
        compare(left, true, "and nothing holds the page");
        button(dialog, "acceptButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(made.session.discardCalls, 0);
        compare(made.win.opened.length, 0);
    }

    // The measurement walks the analysis tree on a worker thread, so it
    // mostly lands with the page already up.
    function test_saysSoWhenTheMeasurementArrivesAfterThePageIsUp() {
        const host = makeHost({});
        const dialog = findByObjectName(host, "lowSpaceDialog");
        compare(dialog.opened, false, "nothing to say until the numbers are in");
        const session = host.registry.session;
        session.stickBytesCapacity = 30 * testCase.gb;
        session.stickBytesFree = 300 * testCase.mb;
        session.backupBytesWorstCase = 812 * testCase.mb;
        session.backupMayNotFit = true;
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("812 MB") >= 0);
    }

    function test_saysItOnce() {
        const host = makeHost(testCase.tight);
        const dialog = findByObjectName(host, "lowSpaceDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        // Not `opened`: a style that fades it out shows it for longer.
        tryCompare(dialog, "visible", false);
        host.registry.session.backupMayNotFit = false;
        host.registry.session.backupMayNotFit = true;
        wait(50);
        compare(dialog.visible, false);
    }

    function test_freeUpSpaceOpensFromTheNotice() {
        const made = makeHostInWindow(testCase.tight);
        const dialog = findByObjectName(made.host, "lowSpaceDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("Free Up Space") >= 0);
        button(dialog, "lowSpaceFreeUpButton").clicked();
        compare(made.win.opened, [["WHALESHARK", "/x/PIONEER", "/x/Engine Library"]]);
        tryCompare(dialog, "visible", false);
    }

    // Free Up Space cannot take ticks while a page has changes staged, this
    // one or another.
    function test_theNoticeOffersNoFreeUpSpaceWithChangesStaged() {
        const made = makeHostInWindow(Object.assign({}, testCase.tight, {dirty: true, pendingCount: 2}));
        const dialog = findByObjectName(made.host, "lowSpaceDialog");
        tryCompare(dialog, "opened", true);
        verify(!button(dialog, "lowSpaceFreeUpButton").visible);
        verify(dialog.detailText.indexOf("Free Up Space") < 0, dialog.detailText);
        button(dialog, "acceptButton").clicked();
        compare(made.session.pendingCount, 2, "nothing is discarded");
    }

    function test_freeUpSpaceItselfHasNoNotice() {
        const made = makeHostInWindow(testCase.tight, {feature: "free-up-space"});
        wait(50);
        compare(findByObjectName(made.host, "lowSpaceDialog").visible, false);
        compare(made.host.canOpenFreeUpSpace, false);
    }

    Component {
        id: stackComponent
        StackView { width: 800; height: 600 }
    }
    Component {
        id: coverComponent
        Rectangle { color: "black" }
    }
    function makeStack(sessionProps) {
        const session = createTemporaryObject(sessionComponent, testCase, sessionProps);
        const registry = createTemporaryObject(registryComponent, testCase, {session: session});
        const stack = createTemporaryObject(stackComponent, testCase);
        const host = stack.push(hostComponent, {registry: registry, libraryId: "EB9F-F032",
                                                stickLabel: "WHALESHARK"}, StackView.Immediate);
        verify(host !== null);
        return {session: session, stack: stack, host: host, dialog: findByObjectName(host, "lowSpaceDialog")};
    }

    // The measurement can land while another page covers this one, a track's
    // details over Browse Library.
    function test_waitsWhileItsPageIsCoveredByAnother() {
        const made = makeStack(Object.assign({}, testCase.tight, {backupMayNotFit: false}));
        made.stack.push(coverComponent, {}, StackView.Immediate);
        // The premise the host relies on: StackView hides what is underneath.
        tryCompare(made.host, "visible", false);
        made.session.backupMayNotFit = true;
        // visible, not just opened: opened only turns true once the enter
        // transition has finished. And long enough for that to have run.
        wait(400);
        compare(made.dialog.visible, false, "nothing over a page that is not showing");
        made.stack.pop(StackView.Immediate);
        tryCompare(made.host, "visible", true);
        tryCompare(made.dialog, "opened", true);
    }

    // Up when a push covers the page: it must not stay over the new top page,
    // and comes back with its own.
    function test_goesAwayIfItsPageIsCoveredWhileItIsUp() {
        const made = makeStack(testCase.tight);
        tryCompare(made.dialog, "opened", true);
        made.stack.push(coverComponent, {}, StackView.Immediate);
        tryCompare(made.host, "visible", false);
        tryCompare(made.dialog, "visible", false);
        made.stack.pop(StackView.Immediate);
        tryCompare(made.dialog, "opened", true);
    }

    // --- a save that does not fit ------------------------------------------

    // The save's own words, not the summary of a save that stopped half way.
    function test_aSaveWithoutRoomSaysWhatItNeedsAndKeepsTheChanges() {
        const made = makeHostInWindow({dirty: true, pendingCount: 2});
        made.session.saveFinished({noRoom: true, error: testCase.refusal, written: 0, total: 2});
        const dialog = findByObjectName(made.host, "noRoomDialog");
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(made.host, "summaryDialog").visible, false);
        compare(dialog.title, "Not enough room on WHALESHARK");
        compare(dialog.headline, "Your 2 changes are not saved yet. They are still staged.");
        verify(dialog.detailText.indexOf(testCase.refusal) === 0, dialog.detailText);
        const dismissed = createTemporaryObject(signalSpy, testCase, {target: made.host, signalName: "summaryDismissed"});
        button(dialog, "noRoomKeepButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(made.session.pendingCount, 2);
        compare(made.session.discardCalls, 0);
        compare(dismissed.count, 1);
        compare(made.win.opened.length, 0);
    }

    // Nothing to press that would discard: nothing said to be lost.
    function test_withoutFreeUpSpaceNothingIsSaidToBeLost() {
        const host = makeHost({dirty: true, pendingCount: 2});
        host.registry.session.saveFinished({noRoom: true, error: testCase.refusal, written: 0, total: 2});
        const dialog = findByObjectName(host, "noRoomDialog");
        tryCompare(dialog, "opened", true);
        verify(!button(dialog, "noRoomFreeUpButton").visible);
        compare(dialog.detailText, testCase.refusal);
    }

    function test_anotherErrorStillGetsTheSummary() {
        const made = makeHostInWindow({dirty: true, pendingCount: 1});
        made.session.saveFinished({noRoom: false, error: "The disk said no.", written: 0, total: 1});
        tryCompare(findByObjectName(made.host, "summaryDialog"), "opened", true);
        compare(findByObjectName(made.host, "noRoomDialog").visible, false);
    }

    // Saved on the way out and refused: the page stays, with what is staged,
    // and a later save does not leave by itself.
    function test_aLeaveThatWaitedForTheSaveIsDropped() {
        const made = makeHostInWindow({dirty: true, pendingCount: 1});
        let left = false;
        made.host.requestLeave(() => { left = true; });
        const unsaved = findByObjectName(made.host, "unsavedDialog");
        tryCompare(unsaved, "opened", true);
        unsaved.saveRequested();
        unsaved.close();
        compare(made.session.saveCalls, 1);
        verify(made.host.leavingAfterSave);
        made.session.saveFinished({noRoom: true, error: testCase.refusal, written: 0, total: 1});
        const dialog = findByObjectName(made.host, "noRoomDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Your change is not saved yet. It is still staged.");
        button(dialog, "noRoomKeepButton").clicked();
        compare(left, false);
        verify(!made.host.leavingAfterSave);
    }

    // Free Up Space needs the changes out of the way. One goes at once, for
    // more the page asks as its Cancel button does.
    function test_freeUpSpaceDiscardsFirst_data() {
        return [
            {tag: "one", pending: 1, lost: "Your 1 unsaved change will be lost.", answer: "", opens: true},
            {tag: "more, agreed", pending: 3, lost: "Your 3 unsaved changes will be lost.",
             answer: "confirmDiscardButton", opens: true},
            {tag: "more, kept", pending: 3, lost: "Your 3 unsaved changes will be lost.",
             answer: "keepEditingButton", opens: false}];
    }
    function test_freeUpSpaceDiscardsFirst(data) {
        const made = makeHostInWindow({dirty: true, pendingCount: data.pending});
        made.session.saveFinished({noRoom: true, error: testCase.refusal, written: 0, total: data.pending});
        const dialog = findByObjectName(made.host, "noRoomDialog");
        tryCompare(dialog, "opened", true);
        compare(button(dialog, "noRoomFreeUpButton").text, "Discard and free up space");
        verify(dialog.detailText.indexOf(data.lost) >= 0, "says what is lost: " + dialog.detailText);
        button(dialog, "noRoomFreeUpButton").clicked();
        if (data.answer.length > 0) {
            const asked = findByObjectName(made.host, "discardDialog");
            tryCompare(asked, "opened", true);
            compare(made.win.opened.length, 0, "not before the answer");
            button(asked, data.answer).clicked();
            tryCompare(asked, "visible", false);
        }
        compare(made.win.opened.length, data.opens ? 1 : 0);
        compare(made.session.pendingCount, data.opens ? 0 : data.pending);
        if (!data.opens) {
            // Kept: a later Cancel discards, and goes nowhere.
            made.host.requestDiscard();
            const asked = findByObjectName(made.host, "discardDialog");
            tryCompare(asked, "opened", true);
            button(asked, "confirmDiscardButton").clicked();
            compare(made.session.pendingCount, 0);
            compare(made.win.opened.length, 0);
        }
    }
}
