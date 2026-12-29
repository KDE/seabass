// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The edit-mode dialogs and the Save overlay, each driven by a fake
// session object: what they say, which button is the safe default, and
// what they ask the session to do.
TestCase {
    id: testCase
    name: "EditModeDialogs"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: sessionComponent
        QtObject {
            property string libraryId: "EB9F-F032"
            property string stickLabel: "A3"
            property string state: "idle"
            property bool dirty: false
            property bool writing: false
            property int pendingCount: 0
            property var pendingDescriptions: []
            property string writeLabel: ""
            property string writeNotice: ""
            property bool waitingToPutBack: false
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            property int deletesTogether: 0
            property bool stickPresent: true
            property string stickIdentityStrength: "hardware"
            property var calls: []
            function save() { calls.push("save"); }
            function discard() { calls.push("discard"); }
            function cancelWrite() { calls.push("cancelWrite"); cancelRequested = true; }
        }
    }

    Component { id: saveOverlayComponent; SaveOverlayButton {} }
    Component { id: unsavedComponent; UnsavedChangesDialog {} }
    Component { id: writeProgressComponent; WriteProgressDialog {} }
    Component { id: summaryComponent; OperationSummaryDialog {} }
    // Stands in for the window's toast (Main.qml's sayDone): a clean
    // result is said here instead of in the dialog (#316).
    Component {
        id: toastSinkComponent
        QtObject {
            property string text: ""
            property int count: 0
            function sayDone(t) { text = t; count++; }
        }
    }
    Component { id: lockedComponent; LockedLibraryDialog {} }
    // Stands in for EditSessionRegistry: only isLockedByOther() is asked.
    Component {
        id: lockRegistryComponent
        QtObject {
            property bool locked: true
            function isLockedByOther(id) { return locked; }
        }
    }
    Component { id: stickRemovedComponent; StickRemovedDialog {} }
    Component { id: spyComponent; SignalSpy {} }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        var children = item.children ? item.children : [];
        for (var i = 0; i < children.length; ++i) kids.push(children[i]);
        for (var j = 0; j < kids.length; ++j) {
            var found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    function shot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(testCase);
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

    function test_saveOverlayEnablesWithChangesAndSaves() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var overlay = createTemporaryObject(saveOverlayComponent, testCase, {session: session});
        waitForRendering(overlay);
        var button = findByObjectName(overlay, "saveButton");
        verify(button !== null);
        compare(button.enabled, false);
        compare(findByObjectName(overlay, "pendingBadge").visible, false);

        session.dirty = true;
        session.state = "editing";
        session.pendingCount = 3;
        session.pendingDescriptions = ["one", "two", "three"];
        tryCompare(button, "enabled", true);
        compare(findByObjectName(overlay, "pendingBadge").visible, true);
        button.clicked();
        compare(session.calls[session.calls.length - 1], "save");
        shot(overlay, "save-overlay-enabled");

        session.state = "writing";
        session.writing = true;
        tryCompare(button, "enabled", false);
    }

    // A page that still asks something has the button up, and it saves
    // nothing: a click leads to the question. Once something is staged it
    // saves, whatever the page still says.
    function test_saveOverlayWaitsForAnAnswer() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const overlay = createTemporaryObject(saveOverlayComponent, testCase,
                                              {session: session, label: "Export Playlist", blockedText: "1 question left"});
        const spy = createTemporaryObject(spyComponent, testCase, {target: overlay, signalName: "blockedClicked"});
        waitForRendering(overlay);
        const button = findByObjectName(overlay, "saveButton");
        const saves = () => session.calls.filter(call => call === "save").length;
        compare(overlay.visible, true);
        mouseClick(button);
        compare(spy.count, 1);
        keySequence(StandardKey.Save);
        compare(saves(), 0, "neither a click nor Ctrl+S saves");

        session.dirty = true;
        session.state = "editing";
        session.pendingCount = 1;
        session.pendingDescriptions = ["one"];
        compare(findByObjectName(overlay, "saveBlockedLabel").visible, false);
        mouseClick(button);
        compare(saves(), 1, "staged: it saves");
        compare(spy.count, 1);

        // While the page works out what is staged anew, no save at all.
        overlay.held = true;
        compare(button.enabled, false);
        keySequence(StandardKey.Save);
        compare(saves(), 1, "held: Ctrl+S saves nothing");
        overlay.held = false;
        keySequence(StandardKey.Save);
        compare(saves(), 2);

        session.pendingCount = 0;
        session.dirty = false;
        session.state = "writing";
        session.writing = true;
        compare(overlay.visible, true);
        compare(button.enabled, false, "nothing to press while it writes");
    }

    // Held, the question still has a way out that discards nothing, and
    // Return presses nothing. Once the wait ends Return answers it again:
    // Save, or Stay where nothing is staged any more. A button picked
    // meanwhile keeps the focus.
    function test_unsavedChangesDialogAfterAWait_data() {
        return [{tag: "save", staged: true, pick: false, saved: 1, rejected: 0},
                {tag: "nothing staged", staged: false, pick: false, saved: 0, rejected: 1},
                {tag: "stay picked", staged: true, pick: true, saved: 0, rejected: 1},
                {tag: "stay tabbed to", staged: true, pick: true, tab: true, saved: 0, rejected: 1}];
    }
    function test_unsavedChangesDialogAfterAWait(data) {
        const dialog = createTemporaryObject(unsavedComponent, testCase, {pendingCount: 1, saveHeld: true});
        const saved = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "saveRequested"});
        const discarded = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "discardRequested"});
        const rejected = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "rejected"});
        dialog.open();
        tryCompare(dialog, "opened", true);
        const save = findChild(dialog.footer, "saveButton");
        const stay = findChild(dialog.footer, "stayButton");
        compare(save.enabled, false);
        compare(stay.visible, true, "a way out that discards nothing");
        keyClick(Qt.Key_Return);
        compare(dialog.opened, true, "Return presses nothing meanwhile");
        if (data.pick) {
            if (data.tab === true) {
                // As Tab does it: the focus alone, not the default.
                stay.forceActiveFocus(Qt.TabFocusReason);
            } else {
                dialog.selectFooterButton(stay);
            }
            compare(stay.activeFocus, true);
        }
        dialog.saveHeld = false;
        dialog.saveOffered = data.staged;
        if (data.pick) {
            // The refocusing runs from the event loop.
            wait(50);
            compare(stay.highlighted, true, "and Return is seen to mean it");
            compare(stay.visible, true, "not taken from under the hand");
            compare(stay.activeFocus, true);
        } else {
            tryCompare(data.staged ? save : stay, "activeFocus", true);
            compare((data.staged ? save : stay).highlighted, true);
            compare(findChild(dialog.footer, "discardButton").text, data.staged ? "Discard Changes" : "Leave");
            compare(dialog.headline === dialog.message, data.staged, "nothing left is not called changes");
        }
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(saved.count, data.saved);
        compare(rejected.count, data.rejected);
        compare(discarded.count, 0);
    }

    // The wait ended while another window was in use: back in this one,
    // Return answers the question.
    Component { id: otherWindowComponent; Window { width: 100; height: 100 } }
    function test_aWaitOverInTheBackgroundGetsTheFocusLater_data() {
        return [{tag: "save", staged: true, saved: 1, rejected: 0},
                {tag: "nothing staged", staged: false, saved: 0, rejected: 1}];
    }
    function test_aWaitOverInTheBackgroundGetsTheFocusLater(data) {
        const dialog = createTemporaryObject(unsavedComponent, testCase, {pendingCount: 1, saveHeld: true});
        const saved = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "saveRequested"});
        const rejected = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "rejected"});
        dialog.open();
        tryCompare(dialog, "opened", true);
        const button = findChild(dialog.footer, data.staged ? "saveButton" : "stayButton");
        const here = testCase.Window.window;
        const other = createTemporaryObject(otherWindowComponent, null);
        other.show();
        other.requestActivate();
        tryCompare(other, "active", true);
        tryCompare(here, "active", false);
        dialog.saveHeld = false;
        dialog.saveOffered = data.staged;
        wait(50);
        compare(button.activeFocus, false, "the window in use keeps the keyboard");
        other.hide();
        here.requestActivate();
        tryCompare(here, "active", true);
        tryCompare(button, "activeFocus", true);
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(saved.count, data.saved);
        compare(rejected.count, data.rejected);
    }

    // Another question came up on top during the wait (the window's, when it
    // is closed): the focus stays there, and Return answers that one.
    function test_aWaitOverUnderAnotherDialogTakesNoFocus() {
        const under = createTemporaryObject(unsavedComponent, testCase, {pendingCount: 1, saveHeld: true});
        const saved = createTemporaryObject(spyComponent, testCase, {target: under, signalName: "saveRequested"});
        under.open();
        tryCompare(under, "opened", true);
        const over = createTemporaryObject(unsavedComponent, testCase, {pendingCount: 1, saveOffered: false});
        const stayed = createTemporaryObject(spyComponent, testCase, {target: over, signalName: "rejected"});
        over.open();
        tryCompare(over, "opened", true);
        const stay = findChild(over.footer, "stayButton");
        tryCompare(stay, "activeFocus", true);
        under.saveHeld = false;
        wait(50);
        compare(stay.activeFocus, true, "the dialog on top keeps the focus");
        keyClick(Qt.Key_Return);
        tryCompare(over, "visible", false);
        compare(stayed.count, 1);
        compare(saved.count, 0, "nothing is saved underneath");
        compare(under.opened, true);
        under.close();
    }

    function test_unsavedChangesDialogRoutesBothButtons() {
        var dialog = createTemporaryObject(unsavedComponent, testCase, {pendingCount: 2});
        var saveSpy = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "saveRequested"});
        var discardSpy = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "discardRequested"});
        dialog.open();
        tryCompare(dialog, "opened", true);
        compare(dialog.closePolicy, Popup.NoAutoClose);
        verify(findByObjectName(dialog, "messageLabel").text.indexOf("Please save these changes") > 0);
        shot(testCase, "unsaved-changes-dialog");
        findByObjectName(dialog, "saveButton").clicked();
        tryCompare(saveSpy, "count", 1);
        tryCompare(dialog, "opened", false);
        dialog.open();
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "discardButton").clicked();
        tryCompare(discardSpy, "count", 1);
        tryCompare(dialog, "opened", false);
    }

    function test_writeProgressDialogFollowsTheSession() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session});
        compare(dialog.opened, false);
        session.writing = true;
        session.state = "writing";
        session.writeLabel = "Writing cues for Track 7";
        session.writeCurrent = 5;
        session.writeTotal = 31;
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "writeLabel").text, "Writing cues for Track 7");
        compare(findByObjectName(dialog, "countLabel").text, "16%", "mixed units, so a percentage (#58)");
        verify(findByObjectName(dialog, "stickWarning").visible);
        shot(testCase, "write-progress-dialog");
        var cancel = findByObjectName(dialog, "cancelButton");
        compare(cancel.enabled, true);
        cancel.clicked();
        compare(session.calls[session.calls.length - 1], "cancelWrite");
        tryCompare(cancel, "enabled", false);
        session.writing = false;
        tryCompare(dialog, "opened", false);
    }

    // Another program has a library file open (#271): said in full in the
    // warning's place, and gone again once the save carries on.
    function test_writeProgressDialogSaysWhatItWaitsFor() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session});
        session.writing = true;
        tryCompare(dialog, "opened", true);
        const warning = findByObjectName(dialog, "stickWarning");
        const cancel = findByObjectName(dialog, "cancelButton");
        const usual = warning.text;
        session.writeNotice = "Another program has m.db open. Seabass is putting USB Stick A3 back as it was and waits "
            + "for that program. Do not remove the stick. If you close Seabass now, Undo Last Save is offered next time.";
        session.waitingToPutBack = true;
        compare(warning.text, session.writeNotice);
        compare(cancel.enabled, false, "going back cannot be cancelled");
        compare(cancel.text, "Putting back...");
        tryVerify(() => cancel.mapToItem(null, 0, 0).y >= warning.mapToItem(null, 0, warning.height).y, 5000,
                  "Cancel stays under it");
        session.writeNotice = "";
        session.waitingToPutBack = false;
        compare(warning.text, usual);
        compare(cancel.enabled, true);
        session.writing = false;
        tryCompare(dialog, "opened", false);
    }

    // Several tracks deleted by the save go in one go: said from the start,
    // before a Cancel (#564).
    function test_writeProgressDialogSaysWhatCancelDoesToDeletes_data() {
        return [{tag: "none", count: 0, said: false}, {tag: "one", count: 1, said: false}, {tag: "several", count: 300, said: true}];
    }
    function test_writeProgressDialogSaysWhatCancelDoesToDeletes(row) {
        const session = createTemporaryObject(sessionComponent, testCase, {deletesTogether: row.count});
        const dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session});
        session.writing = true;
        tryCompare(dialog, "opened", true);
        const label = findByObjectName(dialog, "deletesTogetherLabel");
        compare(label.visible, row.said);
        if (row.said) {
            compare(label.text, "The 300 tracks are deleted in one go. Cancel before that keeps all of them; once it has begun, "
                + "all of them are deleted, and Undo Last Save brings them back.");
            const warning = findByObjectName(dialog, "stickWarning");
            tryVerify(() => warning.mapToItem(null, 0, 0).y >= label.mapToItem(null, 0, label.height).y, 5000,
                      "above the warning, not under it");
        }
        session.writing = false;
        tryCompare(dialog, "opened", false);
    }

    // Cancel sits under the warning not to remove the stick, not over it,
    // also where the warning wraps, and both are inside the dialog.
    function test_writeProgressDialogCancelIsUnderTheWarning_data() {
        return [{tag: "full width", width: 520}, {tag: "narrow, the warning wraps", width: 240}];
    }
    function test_writeProgressDialogCancelIsUnderTheWarning(row) {
        const session = createTemporaryObject(sessionComponent, testCase);
        const dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session, width: row.width});
        session.writeLabel = "The Age Of Love (Charlotte de Witte & Enrico Sangiuliano Remix), The Age Of Love";
        session.writeCurrent = 5;
        session.writeTotal = 31;
        session.writing = true;
        tryCompare(dialog, "opened", true);
        waitForPolish(testCase.Window.window);
        const bottomOf = (item) => item.mapToItem(null, 0, item.height).y;
        const warning = findByObjectName(dialog, "stickWarning");
        const cancel = findByObjectName(dialog, "cancelButton");
        const cancelTop = cancel.mapToItem(null, 0, 0).y;
        verify(warning.height > 0);
        verify(cancelTop >= bottomOf(warning), "Cancel from " + cancelTop + ", the warning to " + bottomOf(warning));
        verify(bottomOf(cancel) <= bottomOf(dialog.background), "Cancel is inside the dialog");
        session.writing = false;
        tryCompare(dialog, "visible", false);
    }

    // The dialog keeps its size through a save: one line for what is
    // being written, however long the track's name, and a count line that
    // stays in place when a phase has nothing to count. It used to wrap a
    // long title onto a second line and jump with every track.
    function test_writeProgressDialogKeepsItsSize() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session});
        session.writeLabel = "Buggy, Yotto";
        session.writeCurrent = 1;
        session.writeTotal = 40;
        session.writing = true;
        tryCompare(dialog, "opened", true);
        wait(300);
        var height = dialog.height;
        var width = dialog.width;
        var label = findByObjectName(dialog, "writeLabel");
        var labelHeight = label.height;

        session.writeLabel = "The Age Of Love (Charlotte de Witte & Enrico Sangiuliano Remix, Edit), The Age Of Love, "
            + "with a title long enough to have needed a second line and then some";
        wait(100);
        compare(label.lineCount, 1, "one line, elided");
        compare(label.height, labelHeight);
        compare(dialog.height, height, "a long title does not make the dialog taller");
        compare(dialog.width, width, "nor wider");

        // A phase with nothing to count: the count line stays, empty.
        session.writeLabel = "Committing changes to the stick";
        session.writeTotal = 0;
        wait(100);
        compare(dialog.height, height, "nor does a phase without a count make it shorter");
        session.writing = false;
        tryCompare(dialog, "opened", false);
    }

    // A save over before the dialog has finished opening (nine rows that
    // all skip take a few milliseconds; the open animates for 220 ms):
    // the dialog still closes, rather than staying up modal with no way
    // to dismiss it, which read as a frozen Seabass.
    function test_writeProgressDialogClosesAfterAnInstantSave() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var dialog = createTemporaryObject(writeProgressComponent, testCase, {session: session});
        session.writing = true;
        session.writing = false;
        verify(!dialog.opened, "the open has not finished yet");
        // Long enough for the enter animation to run: the dialog must
        // then be closed, not left open.
        wait(600);
        tryCompare(dialog, "opened", false);
        tryCompare(dialog, "visible", false);
    }

    // Return closes the summary. Its OK button called the base dialog's
    // functions through an id that only the base file can see, so the key
    // raised a ReferenceError and the dialog had to be clicked away; the
    // same slip sat in four more dialogs.
    function test_returnClosesTheSummary() {
        var dialog = createTemporaryObject(summaryComponent, testCase);
        dialog.show({written: 2, total: 3, skipped: 1, unit: "tracks", cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        wait(350);  // the open animation, and the focus that follows it
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "opened", false, 2000);
    }

    function test_summaryDialogCountsAndReasons() {
        var dialog = createTemporaryObject(summaryComponent, testCase);
        dialog.show({written: 5, total: 31, unit: "tracks", cancelled: true, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "5 of 31 tracks written.");
        verify(findByObjectName(dialog, "detailLabel").text.indexOf("Stopped at your request") === 0);
        compare(dialog.title, "Cancelled");
        shot(testCase, "operation-summary-dialog");
        findByObjectName(dialog, "okButton").clicked();
        tryCompare(dialog, "opened", false);

        dialog.show({written: 2, total: 9, unit: "backups", verb: "deleted", cancelled: false, error: "disk gone"});
        compare(findByObjectName(dialog, "countLabel").text, "2 of 9 backups deleted.");
        compare(findByObjectName(dialog, "detailLabel").text, "Then: disk gone");
        compare(dialog.title, "Stopped with an error");
        dialog.close();
    }

    // Everything was written and something after it was not finished -- a
    // write-ahead log that would not fold. The save is NOT reported as
    // failed (that would have the user save again and apply the same
    // removals twice), so this is the only thing that tells them at all.
    // It went unrendered once already: the summary carried the key and no
    // dialog read it, which showed the state as a silent "Done".
    function test_summaryDialogShowsAWarningWithoutCallingItAFailure() {
        var dialog = createTemporaryObject(summaryComponent, testCase);
        dialog.show({written: 3, total: 3, unit: "groups", verb: "cleaned up", cancelled: false, error: "",
                     warning: "Device Library Plus kept 4152 bytes in its write-ahead log"});
        tryCompare(dialog, "opened", true);
        // Complete counts read without the "n of n" -- see test_countSentenceShapes(complete).
        compare(findByObjectName(dialog, "countLabel").text, "3 groups cleaned up.");
        compare(dialog.title, "Done, with something left over");
        compare(dialog.severity, SeabassDialog.Warning);
        compare(findByObjectName(dialog, "detailLabel").text,
                "Device Library Plus kept 4152 bytes in its write-ahead log");
        // Carried is not shown: the whole point of this round was a value
        // the summary held and no dialog rendered.
        compare(findByObjectName(dialog, "detailLabel").visible, true);
        dialog.close();

        // And a cancel outranks it: "Stopped at your request" is the more
        // important fact, so a summary carrying both still reads Cancelled.
        dialog.show({written: 1, total: 8, unit: "groups", cancelled: true, error: "",
                     warning: "Device Library Plus kept 4152 bytes in its write-ahead log"});
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Cancelled");
        // Warning, not Info: a plain cancel has always been Warning here
        // (see the severity ternary), and a cancel carrying a warning is
        // certainly not milder than one without.
        compare(dialog.severity, SeabassDialog.Warning);
        var bothText = findByObjectName(dialog, "detailLabel").text;
        verify(bothText.indexOf("Stopped at your request") === 0, "the cancel comes first");
        verify(bothText.indexOf("write-ahead log") > 0, "and the warning is not dropped");
        dialog.close();
    }

    // A skip is counted in total and not in written: the track had gone,
    // or its image stopped reading, between the scan and the save. The
    // count already shows the shortfall; the detail line says where it
    // went, and the dialog does not call it plain "Done". Before, a skip
    // was a success, and "3 tracks repaired" stood over one repair.
    function test_summaryDialogNamesSkippedChanges() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        dialog.show({written: 1, total: 3, skipped: 2, unit: "tracks", verb: "repaired",
                     cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "1 of 3 tracks repaired.");
        compare(findByObjectName(dialog, "detailLabel").text,
                "2 tracks skipped, because they changed on the stick after the scan. "
                + "The stick's log names each one.");
        compare(findByObjectName(dialog, "detailLabel").visible, true);
        compare(dialog.title, "Done, with some skipped");
        compare(dialog.severity, SeabassDialog.Warning);
        dialog.close();

        // One, and beside an error: both are said, the skip first.
        dialog.show({written: 0, total: 5, skipped: 1, unit: "tracks", verb: "repaired",
                     cancelled: false, error: "disk gone"});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 track skipped, because it changed on the stick after the scan. "
                + "The stick's log names it. Then: disk gone");
        compare(dialog.title, "Stopped with an error");
        dialog.close();

        // None: nothing new appears, and a clean save is a toast, with
        // no dialog waiting for an OK (#316).
        const toast = createTemporaryObject(toastSinkComponent, testCase);
        dialog.toastSink = toast;
        dialog.show({written: 3, total: 3, skipped: 0, unit: "tracks", verb: "repaired",
                     cancelled: false, error: ""});
        compare(dialog.opened, false, "a clean save opens no dialog");
        compare(toast.count, 1);
        compare(toast.text, "3 tracks repaired");
    }

    // A result with nothing to read -- everything written, nothing
    // skipped, failed, cancelled or noted -- is said as a toast and the
    // dialog stays shut (#316). Anything short of that keeps the dialog.
    function test_summaryDialogToastsACleanResult() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const toast = createTemporaryObject(toastSinkComponent, testCase);
        dialog.toastSink = toast;
        dialog.show({written: 3, total: 3, unit: "tracks", verb: "repaired", cancelled: false, error: ""});
        compare(dialog.opened, false, "no dialog for a clean result");
        compare(toast.count, 1);
        compare(toast.text, "3 tracks repaired");
        // A headline leads the toast instead of the count.
        dialog.show({written: 2, total: 2, unit: "tracks", verb: "analysed again",
                     headline: "All tracks analysed again.", cancelled: false, error: ""});
        compare(dialog.opened, false);
        compare(toast.count, 2);
        compare(toast.text, "All tracks analysed again.");
        // A note that needs action keeps the dialog, and no toast is said.
        dialog.show({written: 16, total: 16, unit: "changes", verb: "made", cancelled: false, error: "",
                     notes: "On one track a library was left as it was."});
        tryCompare(dialog, "opened", true);
        compare(toast.count, 2, "no toast when there is something to read");
        compare(dialog.title, "Done");
        dialog.close();
        // So does a skip.
        dialog.show({written: 2, total: 3, skipped: 1, unit: "tracks", verb: "repaired", cancelled: false,
                     error: ""});
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Done, with some skipped");
        dialog.close();
        // And an error.
        dialog.show({written: 2, total: 3, unit: "tracks", cancelled: false, error: "disk gone"});
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Stopped with an error");
        dialog.close();
    }

    // #410: a change that found what it was for there already (a track the
    // playlist holds) is no skip and nothing written. A save of only such
    // changes lands whole and says so; beside real adds it is counted on
    // its own, never as added.
    function test_summaryDialogSaysWhatWasThereAlready() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const toast = createTemporaryObject(toastSinkComponent, testCase);
        dialog.toastSink = toast;
        dialog.show({written: 0, total: 0, skipped: 0, alreadyDone: 1, unit: "playlist entries", verb: "added",
                     cancelled: false, error: ""});
        compare(dialog.opened, false, "nothing went wrong: no dialog");
        compare(toast.count, 1);
        compare(toast.text, "1 playlist entry already there, nothing added");
        dialog.show({written: 2, total: 2, skipped: 0, alreadyDone: 1, unit: "playlist entries", verb: "added",
                     cancelled: false, error: ""});
        compare(toast.count, 2);
        compare(toast.text, "2 playlist entries added; 1 was already there");
        dialog.show({written: 1, total: 1, skipped: 0, alreadyDone: 3, unit: "playlist entries", verb: "added",
                     cancelled: false, error: ""});
        compare(toast.text, "1 playlist entry added; 3 were already there");
        // Opened for something else, the count says it too.
        dialog.show({written: 1, total: 1, skipped: 0, alreadyDone: 2, unit: "playlist entries", verb: "added",
                     cancelled: false, error: "", notes: "Something to read."});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "1 playlist entry added. 2 were already there.");
        compare(dialog.title, "Done");
        dialog.close();
    }

    // A track Sync left alone (#155: it could not tell which OneLibrary row
    // its cue points belong to) is a skip too, but it did not change on the
    // stick after the scan: saying so stood right above the note saying
    // why it was really left. Each is counted and said on its own.
    function test_summaryDialogTellsLeftAloneFromChangedOnTheStick() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const leftAloneOne = "1 track left alone, because its cue points could not be written safely.";

        // Only left alone: no word of the stick having changed.
        dialog.show({written: 2, total: 3, skipped: 1, leftAlone: 1, unit: "tracks", verb: "synchronised",
                     cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "2 of 3 tracks synchronised.");
        compare(findByObjectName(dialog, "detailLabel").text, leftAloneOne);
        compare(dialog.title, "Done, with some skipped");
        dialog.close();

        // Both: each count said once, and correctly.
        dialog.show({written: 1, total: 6, skipped: 5, leftAlone: 2, unit: "tracks", verb: "synchronised",
                     cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "3 tracks skipped, because they changed on the stick after the scan. "
                + "The stick's log names each one. "
                + "2 tracks left alone, because their cue points could not be written safely.");
        dialog.close();

        // None left alone: the changed-on-the-stick sentence as before.
        dialog.show({written: 1, total: 2, skipped: 1, leftAlone: 0, unit: "tracks", verb: "synchronised",
                     cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 track skipped, because it changed on the stick after the scan. The stick's log names it.");
        dialog.close();
    }

    // A playlist order Save could not put in (#384: two playlists of one
    // name in a library, no such folder there) is left alone with a note
    // saying why: the summary points at that note, never at the stick
    // having changed after the scan nor at cue points.
    function test_summaryDialogPointsALeftAloneWithANoteAtTheNote() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const note = "The new order of the top level of the playlist list is not saved in any library: rekordbox "
            + "has two playlists called \"Playlist\" there, and Seabass cannot tell them apart. Rename one of "
            + "them, then drag again.";
        dialog.show({written: 3, total: 4, skipped: 1, leftAlone: 1, leftAloneNoted: 1, unit: "playlist entries",
                     verb: "moved", cancelled: false, error: "", notes: note});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "3 of 4 playlist entries moved.");
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 playlist entry left alone; the note below says why.\n" + note);
        compare(dialog.title, "Done, with some skipped");
        dialog.close();

        // Beside a track Sync left alone and one changed on the stick:
        // each said once, with its own reason.
        dialog.show({written: 1, total: 5, skipped: 4, leftAlone: 3, leftAloneNoted: 2, unit: "changes",
                     verb: "made", cancelled: false, error: "", notes: note + "\n" + note});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 change skipped, because it changed on the stick after the scan. The stick's log names it. "
                + "1 change left alone, because its cue points could not be written safely. "
                + "2 changes left alone; the notes below say why.\n" + note + "\n" + note);
        dialog.close();

        // One noted beside another change's note: "note", by the count of
        // the noted ones, not of the lines.
        const other = "From rekordbox, 4 beat grids copied.";
        dialog.show({written: 3, total: 4, skipped: 1, leftAlone: 1, leftAloneNoted: 1, unit: "changes",
                     verb: "made", cancelled: false, error: "", notes: note + "\n" + other});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 change left alone; the note below says why.\n" + note + "\n" + other);
        dialog.close();
    }

    // An exported track left out at the save (#371): counted in the result
    // line, named below it.
    function test_summaryDialogNamesATrackAnExportLeftOut() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const note = "Song was not exported: its file is no longer on the stick it comes from. The other tracks go on "
            + "without it. To have it on this stick too, check it on the stick it comes from, then export the "
            + "playlist again.";
        dialog.show({written: 3, total: 4, skipped: 1, leftAlone: 1, leftAloneNoted: 1, unit: "tracks",
                     verb: "imported", cancelled: false, error: "", notes: note});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "3 of 4 tracks imported.");
        compare(findByObjectName(dialog, "detailLabel").text, "1 track left alone; the note below says why.\n" + note);
        dialog.close();
    }

    // A change not written because it met a damaged Engine row, or is of
    // the same unit as one that did, is a skip too: it neither changed on
    // the stick after the scan nor was left alone by Sync, and the save's
    // note says the row is damaged. It is counted and said on its own.
    function test_summaryDialogSaysADamagedEngineRowSkipOnItsOwn() {
        const dialog = createTemporaryObject(summaryComponent, testCase);

        // Only a damaged row: no word of the stick changing or of Sync.
        dialog.show({written: 2, total: 3, skipped: 1, leftAlone: 0, damagedRow: 1, unit: "tracks",
                     verb: "synchronised", cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "2 of 3 tracks synchronised.");
        compare(findByObjectName(dialog, "detailLabel").text,
                "1 track not written, because of a damaged Engine row. The stick's log names it.");
        compare(dialog.title, "Done, with some skipped");
        dialog.close();

        // All three kinds: each count said once, and correctly.
        dialog.show({written: 1, total: 7, skipped: 6, leftAlone: 1, damagedRow: 2, unit: "tracks",
                     verb: "synchronised", cancelled: false, error: ""});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "detailLabel").text,
                "3 tracks skipped, because they changed on the stick after the scan. "
                + "The stick's log names each one. "
                + "1 track left alone, because its cue points could not be written safely. "
                + "2 tracks not written, because of a damaged Engine row. The stick's log names each one.");
        dialog.close();
    }

    // A part of the save the count cannot say (the beat grids and
    // waveforms a sync copied with its tracks): said after everything
    // else, never in place of it, and the save stays plain Done.
    function test_summaryDialogSaysTheNotesBesideTheCount() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const note = "From rekordbox, 4 beat grids and 4 waveforms copied, 3 tracks now load without analysis.";
        dialog.show({written: 16, total: 16, unit: "changes", verb: "made", cancelled: false, error: "", notes: note});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "countLabel").text, "16 changes made.");
        compare(findByObjectName(dialog, "detailLabel").text, note);
        compare(findByObjectName(dialog, "detailLabel").visible, true);
        compare(dialog.title, "Done");
        dialog.close();

        // Beside a cancel: the cancel first, the note after it.
        dialog.show({written: 3, total: 16, unit: "changes", verb: "made", cancelled: true, error: "", notes: note});
        tryCompare(dialog, "opened", true);
        const both = findByObjectName(dialog, "detailLabel").text;
        verify(both.indexOf("Stopped at your request") === 0, both);
        verify(both.indexOf(note) > 0, "the note is not dropped");
        dialog.close();
    }

    // "The log says which, and why" comes with a link that opens it; a
    // summary that does not mention the log has none.
    function test_summaryDialogOpensTheLogItPointsAt() {
        const dialog = createTemporaryObject(summaryComponent, testCase);
        const opened = [];
        let opens = true;
        dialog.openUrl = url => { opened.push(url); return opens; };
        const url = "file:///media/A%233/Seabass/seabass.log";
        const said = {written: 114, total: 114, unit: "tracks", verb: "analysed again", cancelled: false, error: "",
                      logUrl: url};
        dialog.show(Object.assign({notes: "On 2 tracks analysed again a library was left as it was "
                                          + "(the log says which, and why)."}, said));
        tryCompare(dialog, "opened", true);
        const link = findByObjectName(dialog, "openLogLink");
        const place = findByObjectName(dialog, "logPlaceLabel");
        compare(link.visible, true);
        verify(waitForPolish(dialog.contentItem.Window.window));
        mouseClick(link);
        compare(opened.length, 1);
        compare(opened[0], url);
        compare(place.visible, false);
        compare(dialog.opened, true, "the dialog stays, to read on");
        opens = false;
        link.forceActiveFocus();
        keyClick(Qt.Key_Return);
        compare(opened.length, 2, "by the keyboard too");
        compare(place.visible, true, "not opened: where it is");
        compare(dialog.opened, true);
        dialog.close();
        tryCompare(dialog, "visible", false);

        dialog.show(Object.assign({notes: "4 beat grids copied."}, said));
        tryCompare(dialog, "opened", true);
        compare(link.visible, false, "nothing said about a log");
        compare(place.visible, false);
        dialog.close();
    }

    function test_lockedLibraryDialogDefaultsToStayingSafe() {
        var dialog = createTemporaryObject(lockedComponent, testCase);
        var spy = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "removeLockRequested"});
        dialog.openFor("EB9F-F032", {hostname: "studio", pid: 4242, startedAtUtc: "2026-09-06T10:00:00Z"});
        tryCompare(dialog, "opened", true);
        var message = findByObjectName(dialog, "messageLabel").text;
        verify(message.indexOf("This library is currently locked by another instance of Seabass.") === 0);
        verify(message.indexOf("(Don't come complaining.)") > 0);
        verify(findByObjectName(dialog, "holderLabel").text.indexOf("studio (process 4242)") > 0);
        // The safe choice is the accept (default) role; removing the lock is
        // the destructive one.
        compare(findByObjectName(dialog, "staySafeButton").DialogButtonBox.buttonRole, DialogButtonBox.AcceptRole);
        compare(findByObjectName(dialog, "removeLockButton").DialogButtonBox.buttonRole, DialogButtonBox.DestructiveRole);
        shot(testCase, "locked-library-dialog");
        findByObjectName(dialog, "staySafeButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(spy.count, 0);
        dialog.openFor("EB9F-F032", {});
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "holderLabel").visible, false);
        findByObjectName(dialog, "removeLockButton").clicked();
        tryCompare(spy, "count", 1);
        tryCompare(dialog, "opened", false);
    }

    // While the dialog is open it watches the lock: when the other
    // instance lets go (released cookie or dead pid, both via the
    // registry's probe), the dialog closes by itself, no click. A lock
    // still held keeps it open.
    function test_lockedLibraryDialogClosesWhenTheOtherInstanceLetsGo() {
        const registry = createTemporaryObject(lockRegistryComponent, testCase, {locked: true});
        const dialog = createTemporaryObject(lockedComponent, testCase, {registry: registry});
        dialog.openFor("EB9F-F032", {hostname: "studio", pid: 4242, startedAtUtc: "2026-09-06T10:00:00Z"});
        tryCompare(dialog, "opened", true);
        // Still held: several watch ticks pass and the dialog stays open.
        wait(2600);
        compare(dialog.opened, true, "a lock still held keeps the dialog open");
        // Released: the dialog closes without any input.
        registry.locked = false;
        tryCompare(dialog, "opened", false, 5000, "the dialog closes by itself once the lock is released");
    }

    function test_stickRemovedDialogWaitsForTheSameStick() {
        var session = createTemporaryObject(sessionComponent, testCase, {stickPresent: false, stickIdentityStrength: ""});
        var dialog = createTemporaryObject(stickRemovedComponent, testCase, {session: session});
        var discardSpy = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "discardRequested"});
        var understoodSpy = createTemporaryObject(spyComponent, testCase, {target: dialog, signalName: "understood"});
        tryCompare(dialog, "opened", true);
        verify(findByObjectName(dialog, "messageLabel").text.indexOf("USB Stick A3 has been removed while editing.") === 0);
        var understood = findByObjectName(dialog, "understoodButton");
        compare(understood.enabled, false);
        // A card is told again only in the reader it was in (#626).
        verify(findByObjectName(dialog, "presenceLabel").text.indexOf("same card reader or adapter") > 0);
        shot(testCase, "stick-removed-dialog");

        session.stickPresent = true;
        session.stickIdentityStrength = "hardware";
        tryCompare(understood, "enabled", true);
        verify(findByObjectName(dialog, "presenceLabel").text.indexOf("serial number") > 0);
        understood.clicked();
        tryCompare(understoodSpy, "count", 1);
        tryCompare(dialog, "opened", false);
        compare(discardSpy.count, 0);

        // Gone again, and discarded this time. `opened` drops as soon as
        // the close starts; wait for the exit transition to finish before
        // reopening, or the reopen is lost to it.
        dialog.session = null;
        tryCompare(dialog, "opened", false);
        tryCompare(dialog, "visible", false);
        session.stickPresent = false;
        dialog.session = session;
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "discardButton").clicked();
        tryCompare(discardSpy, "count", 1);
    }

    // How the summary says what happened. The shapes matter more than
    // the words: a complete run and a partial one have to look
    // different at a glance, and counting one of something must not
    // read like counting several.
    function test_countSentenceShapes_data() {
        return [
            // Complete: no "of", because comparing two identical numbers
            // to learn that nothing was left is work the reader should
            // not have to do.
            {tag: "complete", written: 27, total: 27, unit: "cues", verb: "removed",
             expected: "27 cues removed."},
            // Incomplete: the shortfall is the whole point, so it is named.
            {tag: "partial", written: 5, total: 31, unit: "tracks", verb: "synchronised",
             expected: "5 of 31 tracks synchronised."},
            // One of something is singular, including the -ies case.
            {tag: "one", written: 1, total: 1, unit: "cues", verb: "added",
             expected: "1 cue added."},
            {tag: "one entry", written: 1, total: 1, unit: "entries", verb: "removed",
             expected: "1 entry removed."},
            {tag: "one setting", written: 1, total: 1, unit: "settings", verb: "saved",
             expected: "1 setting saved."},
            // One of several stays plural on the total, singular on the count.
            {tag: "one of many", written: 1, total: 9, unit: "groups", verb: "cleaned up",
             expected: "1 of 9 groups cleaned up."},
            // Nothing went through: still plural, still says so.
            {tag: "none", written: 0, total: 4, unit: "cues", verb: "removed",
             expected: "0 of 4 cues removed."},
        ];
    }

    function test_countSentenceShapes(row) {
        var dialog = createTemporaryObject(summaryComponent, testCase);
        verify(dialog !== null);
        dialog.show({written: row.written, total: row.total, unit: row.unit, verb: row.verb,
                     cancelled: false, error: ""});
        compare(findByObjectName(dialog, "countLabel").text, row.expected);
        dialog.close();
    }
}
