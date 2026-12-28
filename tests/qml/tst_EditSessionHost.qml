// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// EditSessionHost with a fake registry and session: the leave guard
// (leave at once when clean, ask when dirty, save-then-leave, discard-
// then-leave), the summary after a save, and the lock refusal.
TestCase {
    id: testCase
    name: "EditSessionHost"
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
            property bool writingPassively: false
            property string backgroundSaveTag: ""
            property string backgroundTag: ""
            property int pendingCount: 0
            property var pendingDescriptions: []
            property int playlistsEdited: 0
            property string editorOwner: ""
            property string writeLabel: ""
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            property bool stickPresent: true
            property string stickIdentityStrength: "hardware"
            property var calls: []
            signal saveFinished(var summary)
            signal lockRefused(var holder)
            property bool interruptedSave: false
            property bool saveFinishesInterruptedFirst: false
            function save() { calls.push("save"); }
            function confirmCarryOn() { calls.push("confirmCarryOn"); }
            function saveInBackground() { calls.push("saveInBackground"); }
            signal writeRefused(string message)
            function discard() { calls.push("discard"); dirty = false; pendingCount = 0; state = "idle"; }
            function undoLastSave() { calls.push("undoLastSave"); }
            function undoLastSaveOverAsked() { calls.push("undoLastSaveOverAsked"); }
            function declineUndoQuestion() { calls.push("declineUndoQuestion"); }
            function cancelWrite() { calls.push("cancelWrite"); }
        }
    }

    Component {
        id: registryComponent
        QtObject {
            property var session: null
            property var calls: []
            property bool quitAfterSave: false
            function openSession(id, label, rb, engine) { calls.push("open:" + id); return session; }
            function closeSession(id) { calls.push("close:" + id); }
            function removeLock(id) { calls.push("removeLock:" + id); }
        }
    }

    Component {
        id: hostComponent
        EditSessionHost { width: 800; height: 600 }
    }

    // A page with its host, as the pages pushed onto Main's StackView.
    Component {
        id: pageComponent
        // A Page, as the real pages are: a Page moves its children into
        // its contentItem, so the host is not a direct child of the page.
        Page {
            id: page
            property var registry: null
            property alias host: pageHost
            EditSessionHost {
                id: pageHost
                width: 800
                height: 600
                registry: page.registry
                libraryId: "EB9F-F032"
                stickLabel: "A3"
            }
        }
    }
    Component {
        id: plainPageComponent
        Page {}
    }
    Component {
        id: stackComponent
        StackView { width: 800; height: 600 }
    }

    // Stands in for the window's toast (Main.qml's sayDone): a clean
    // save's summary is said here instead of in the dialog (#316).
    Component {
        id: toastSinkComponent
        QtObject {
            property string text: ""
            property int count: 0
            function sayDone(t) { text = t; count++; }
        }
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        var children = item.children ? item.children : [];
        for (var i = 0; i < children.length; ++i) kids.push(children[i]);
        // Popups declared inside an Item are non-visual children: resources.
        var resources = item.resources ? item.resources : [];
        for (var r = 0; r < resources.length; ++r) kids.push(resources[r]);
        for (var j = 0; j < kids.length; ++j) {
            var found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    function makeHost() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var registry = createTemporaryObject(registryComponent, testCase, {session: session});
        var host = createTemporaryObject(hostComponent, testCase,
                                         {registry: registry, libraryId: "EB9F-F032", stickLabel: "A3"});
        var toast = createTemporaryObject(toastSinkComponent, testCase);
        findByObjectName(host, "summaryDialog").toastSink = toast;
        waitForRendering(host);
        return {session: session, registry: registry, host: host, toast: toast};
    }

    function test_opensTheSessionAndLeavesAtOnceWhenClean() {
        var t = makeHost();
        compare(t.registry.calls[0], "open:EB9F-F032");
        verify(t.host.session === t.session);
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 1);
        compare(findByObjectName(t.host, "unsavedDialog").opened, false);
    }

    // #387: a background save the window owns (Clean Up Duplicates) writes
    // this stick and stages nothing but its own groups: every hosted page of
    // the stick is left at once, the one that started it and the others.
    function test_aBackgroundCleanUpDoesNotHoldThePagesOfItsStick() {
        var t = makeHost();
        t.session.writing = true;
        t.session.writingPassively = true;
        t.session.backgroundSaveTag = "dedup";
        verify(t.host.backgroundSaveRunning);
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 1, "it goes at once");
        compare(findByObjectName(t.host, "writingRefusedDialog").opened, false, "with nothing said that it waits");
        t.session.saveFinished({written: 1, total: 1, error: "", backgroundTag: "dedup"});
        wait(50);
        compare(left, 1, "and no second leave comes with the end of the save");
    }
    // An import's background copy keeps its way: the leave waits for the save.
    function test_anUntaggedBackgroundSaveStillQueuesTheLeave() {
        var t = makeHost();
        t.session.writing = true;
        t.session.writingPassively = true;
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 0);
        compare(findByObjectName(t.host, "writingRefusedDialog").opened, false, "no message for it");
    }

    function test_dirtyAsksThenDiscardsAndLeaves() {
        var t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 2;
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 0);
        var dialog = findByObjectName(t.host, "unsavedDialog");
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "discardButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(t.session.calls[t.session.calls.length - 1], "discard");
        compare(left, 1);
    }

    function test_dirtySavesThenLeavesAfterTheSummary() {
        var t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 2;
        var left = 0;
        t.host.requestLeave(function() { left++; });
        var dialog = findByObjectName(t.host, "unsavedDialog");
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "saveButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(t.session.calls[t.session.calls.length - 1], "save");
        compare(left, 0);

        // The save completed: the session is clean and reports it.
        t.session.dirty = false;
        t.session.pendingCount = 0;
        t.session.state = "idle";
        t.session.saveFinished({written: 2, total: 2, unit: "tracks", verb: "written", cancelled: false, error: ""});
        var summary = findByObjectName(t.host, "summaryDialog");
        // A clean result is a toast, not a dialog (#316); the leave
        // still runs, as if OK had been clicked.
        tryCompare(summary, "opened", false);
        compare(t.toast.count, 1);
        compare(t.toast.text, "2 tracks written");
        compare(left, 1);
    }

    function test_cancelledSaveStaysOnThePage() {
        var t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 5;
        var left = 0;
        t.host.requestLeave(function() { left++; });
        var dialog = findByObjectName(t.host, "unsavedDialog");
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "saveButton").clicked();
        // Cancelled after 2 of 5: still dirty.
        t.session.pendingCount = 3;
        t.session.saveFinished({written: 2, total: 5, unit: "tracks", cancelled: true, error: ""});
        var summary = findByObjectName(t.host, "summaryDialog");
        tryCompare(summary, "opened", true);
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "opened", false);
        compare(left, 0);
        // A later leave asks again.
        t.host.requestLeave(function() { left++; });
        tryCompare(dialog, "opened", true);
        dialog.close();
    }

    // An edit the save left alone is staged again once the stick is read
    // (#425), with the summary open: its line says so from then on, the
    // others stay. Closed, the page says it instead.
    function test_aSummaryNoteIsReplacedWhileTheSummaryIsOpen() {
        const t = makeHost();
        const summary = findByObjectName(t.host, "summaryDialog");
        verify(!t.host.replaceSummaryNote("B was left alone.", "B is staged again."), "no summary open");
        t.session.saveFinished({written: 1, total: 3, skipped: 2, leftAlone: 2, unit: "tracks", verb: "written",
                                cancelled: false, error: "", notes: "A was left alone.\nB was left alone."});
        tryCompare(summary, "opened", true);
        verify(t.host.replaceSummaryNote("B was left alone.", "B is staged again."));
        compare(summary.notes, "A was left alone.\nB is staged again.");
        compare(summary.summary.written, 1, "the rest of the summary stays");
        verify(t.host.replaceSummaryNote("C was left alone.", "C is staged again."));
        verify(t.host.replaceSummaryNote("", "D is staged again."));
        compare(summary.notes, "A was left alone.\nB is staged again.\nC is staged again.\nD is staged again.",
                "without a line of its own it goes after the others, not behind the dialog");
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "visible", false);
        verify(!t.host.replaceSummaryNote("A was left alone.", "A is staged again."), "closed");
    }

    // The page is told that it is left once the save is done.
    function test_leavingAfterSaveIsSaidWhileTheSaveRuns() {
        const t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 1;
        compare(t.host.leavingAfterSave, false);
        t.host.requestLeave(function() {});
        const dialog = findByObjectName(t.host, "unsavedDialog");
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "saveButton").clicked();
        compare(t.host.leavingAfterSave, true);
    }

    function test_plainSaveToastsACleanResultAndStays() {
        var t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 1;
        findByObjectName(t.host, "saveButton").clicked();
        compare(t.session.calls[t.session.calls.length - 1], "save");
        t.session.dirty = false;
        t.session.saveFinished({written: 1, total: 1, unit: "settings", verb: "written", cancelled: false, error: ""});
        var summary = findByObjectName(t.host, "summaryDialog");
        tryCompare(summary, "opened", false);
        compare(t.toast.count, 1);
        compare(t.toast.text, "1 setting written");
    }

    // A page that shows its saves in the summary dialog (Device Profile,
    // Cover Art) says an undo that landed whole as every page does, with
    // no count (#98: it read "1 undo step written."). One that did not
    // land whole keeps the count and its error.
    function test_aWholeUndoToastsChangesUndone() {
        const t = makeHost();
        t.session.saveFinished({written: 1, total: 1, unit: "undo steps", verb: "written", undo: true,
                                cancelled: false, error: ""});
        const summary = findByObjectName(t.host, "summaryDialog");
        tryCompare(summary, "opened", false);
        compare(t.toast.count, 1);
        compare(t.toast.text, "Changes undone.");

        t.session.saveFinished({written: 0, total: 1, unit: "undo steps", verb: "written", undo: true,
                                cancelled: false, error: "Undo Last Save stopped at backup 1: no room."});
        tryCompare(summary, "opened", true);
        compare(summary.title, "Stopped with an error");
        compare(findByObjectName(summary, "countLabel").text, "0 of 1 undo step written.");
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "opened", false);

        // Went back whole: it was no save, and nothing is staged (#418).
        const why = "Undo Last Save stopped: the Engine library could not be put back: the stick is full. "
                  + "Nothing it had restored was kept.";
        t.session.saveFinished({written: 0, total: 1, unit: "undo steps", verb: "written", undo: true,
                                cancelled: false, rolledBack: true, error: why});
        tryCompare(summary, "opened", true);
        compare(summary.title, "Nothing was changed");
        compare(findByObjectName(summary, "countLabel").text, "Nothing was undone. The stick is as it was before.");
        compare(findByObjectName(summary, "detailLabel").text, why);
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "opened", false);

        // A save that did still says that its changes are staged.
        t.session.saveFinished({written: 0, total: 1, unit: "settings", verb: "written", undo: false,
                                cancelled: false, rolledBack: true, error: "no room"});
        tryCompare(summary, "opened", true);
        compare(findByObjectName(summary, "countLabel").text, "Nothing was saved. The stick is as it was before.");
        compare(findByObjectName(summary, "detailLabel").text, "The save stopped because: no room. Your changes are "
                + "still staged, so you can save again once that is fixed.");
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "opened", false);
    }

    // Undo Last Save after a cut-off run asks about what it cannot prove
    // is Seabass's own (#413): the question, not the summary; No puts
    // nothing back, yes undoes over it.
    function test_theUndoQuestionPutsBackOnlyAfterAYes() {
        const t = makeHost();
        const question = "The rekordbox library was changed after the interrupted save, by a player or another "
                         + "program.\n\nSeabass can't tell whether these were changed too: the Engine library, Track "
                         + "one.mp3, Track two.mp3 and 2 more.\n\nPut back: everything goes back to how it was before "
                         + "that save, and such changes are lost.";
        const asked = {written: 0, total: 1, unit: "undo steps", verb: "written", undo: true, cancelled: false,
                       error: question, undoQuestion: question};
        t.session.saveFinished(asked);
        const dialog = findByObjectName(t.host, "undoQuestionDialog");
        const summary = findByObjectName(t.host, "summaryDialog");
        tryCompare(dialog, "opened", true);
        compare(summary.opened, false);
        compare(t.toast.count, 0);
        compare(dialog.headline, question);
        // The stick in the title, as the question names none.
        compare(dialog.title, "Undo Last Save on USB Stick " + t.session.stickLabel);
        waitForRendering(t.host);
        saveScreenshot(t.host, "undo_question_dialog");
        findByObjectName(dialog, "undoQuestionDeclineButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(t.session.calls.indexOf("declineUndoQuestion") >= 0, true);
        compare(t.session.calls.indexOf("undoLastSaveOverAsked"), -1);

        t.session.saveFinished(asked);
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "undoOverAskedButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(t.session.calls.indexOf("undoLastSaveOverAsked") >= 0, true);
    }

    // Ctrl+S is a window shortcut (SaveOverlayButton's Shortcut): it fires only while
    // the window is the active one, and on a bare X server (no window manager) a
    // window that was just shown is not active at once. A test that sends the key
    // waits for the activation it depends on and does not assume the order (#375).
    function activateTheWindow() {
        testCase.Window.window.requestActivate();
        tryCompare(testCase.Window.window, "active", true);
    }

    // Ctrl+S saves whenever the floating button would, and not otherwise
    // (Sebastian 2026-10-17: a staged edit should not need the mouse).
    function test_ctrlSSavesWhenTheButtonIsUp() {
        const t = makeHost();
        activateTheWindow();
        t.host.forceActiveFocus();
        const before = t.session.calls.length;
        keySequence(StandardKey.Save);
        compare(t.session.calls.length, before, "nothing staged: the key does nothing");
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 1;
        tryCompare(findByObjectName(t.host, "saveButton"), "enabled", true);
        // The key is the shortcut's, whose own enabled follows the same state.
        tryCompare(findByObjectName(t.host, "saveShortcut"), "enabled", true);
        keySequence(StandardKey.Save);
        compare(t.session.calls[t.session.calls.length - 1], "save");
        t.session.state = "writing";
        const during = t.session.calls.length;
        keySequence(StandardKey.Save);
        compare(t.session.calls.length, during, "mid-write the key does nothing");
    }

    // An import alone (the page says savesInBackground) is saved in the
    // background: Save and Ctrl+S call saveInBackground(), and the write
    // opens no modal dialog, so the person carries on while the tracks are
    // copied. The page shows the progress itself (ScanPage's panel).
    function test_aBackgroundSaveOpensNoDialog() {
        const t = makeHost();
        t.host.savesInBackground = true;
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 3;
        findByObjectName(t.host, "saveButton").clicked();
        compare(t.session.calls[t.session.calls.length - 1], "saveInBackground");
        activateTheWindow();
        t.host.forceActiveFocus();
        tryCompare(findByObjectName(t.host, "saveShortcut"), "enabled", true);
        keySequence(StandardKey.Save);
        compare(t.session.calls[t.session.calls.length - 1], "saveInBackground", "Ctrl+S too");
        t.session.writingPassively = true;
        t.session.writing = true;
        t.session.state = "writing";
        const dialog = findByObjectName(t.host, "writeProgressDialog");
        wait(400);
        compare(dialog.opened, false, "no modal dialog over the page while the tracks are copied");
        t.session.writing = false;
        t.session.writingPassively = false;
        t.session.state = "idle";
    }

    // Anything else staged beside the import (the page's savesInBackground
    // is false then) saves as ever: save(), and the modal dialog.
    function test_aMixedSaveStaysModal() {
        const t = makeHost();
        t.host.savesInBackground = false;
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 4;
        findByObjectName(t.host, "saveButton").clicked();
        compare(t.session.calls[t.session.calls.length - 1], "save");
        t.session.writing = true;
        t.session.state = "writing";
        const dialog = findByObjectName(t.host, "writeProgressDialog");
        tryCompare(dialog, "opened", true);
        t.session.writing = false;
        t.session.state = "idle";
        tryCompare(dialog, "opened", false);
    }

    // An edit asked for while a save writes is refused by the session, and
    // the refusal is said: what, why, and what to do.
    function test_anEditRefusedWhileWritingIsSaid() {
        const t = makeHost();
        const text = "Not changed: Seabass is copying tracks to USB Stick A3 and writes one change at a time. "
            + "Try again when the copy is done, or cancel the copy.";
        t.session.writeRefused(text);
        const dialog = findByObjectName(t.host, "writingRefusedDialog");
        verify(dialog !== null, "a dialog says the refusal");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, text);
        dialog.close();
        tryCompare(dialog, "opened", false);
    }

    // Every page on the stack hosts the same session (ScanPage over the
    // home page's tools): a refusal is said once, by the page on top. The
    // StackView hides the pages below it, so the hidden host says nothing.
    // Two pages on a StackView, both hosting the one session; the toast of
    // both goes to one sink.
    function makeStack(topHasHost) {
        const session = createTemporaryObject(sessionComponent, testCase);
        const registry = createTemporaryObject(registryComponent, testCase, {session: session});
        const view = createTemporaryObject(stackComponent, testCase);
        const below = view.push(pageComponent, {registry: registry}, StackView.Immediate);
        const top = topHasHost ? view.push(pageComponent, {registry: registry}, StackView.Immediate)
                               : view.push(plainPageComponent, {}, StackView.Immediate);
        const toast = createTemporaryObject(toastSinkComponent, testCase);
        findByObjectName(below.host, "summaryDialog").toastSink = toast;
        if (topHasHost) {
            findByObjectName(top.host, "summaryDialog").toastSink = toast;
        }
        tryCompare(below, "visible", false);
        waitForRendering(view);
        return {session: session, registry: registry, view: view, below: below, top: top, toast: toast};
    }

    function test_aRefusalIsSaidOnceWhenTwoPagesShareTheSession() {
        const t = makeStack(true);
        verify(t.below.host.session === t.top.host.session, "both pages host the one session");
        t.session.writeRefused("Not changed: Seabass is copying tracks to USB Stick A3 and writes one change at a time. "
                               + "Try again when the copy is done, or cancel the copy.");
        tryCompare(findByObjectName(t.top.host, "writingRefusedDialog"), "opened", true);
        wait(50);
        compare(findByObjectName(t.below.host, "writingRefusedDialog").opened, false, "the page below says nothing");
        findByObjectName(t.top.host, "writingRefusedDialog").close();
    }

    // A background copy that lands whole while another page of the same
    // session is in front: said once, as a toast, and no page opens a
    // dialog. One that fell short is said once, in the dialog of the page
    // in front.
    function test_aBackgroundCopyIsSaidOnceWithTwoPages() {
        const t = makeStack(true);
        t.session.saveFinished({passive: true, written: 5, total: 5, unit: "changes", verb: "written",
                                cancelled: false, error: ""});
        wait(50);
        compare(t.toast.count, 1, "one toast for one save");
        compare(findByObjectName(t.top.host, "summaryDialog").opened, false);
        compare(findByObjectName(t.below.host, "summaryDialog").opened, false);

        t.session.saveFinished({passive: true, written: 2, total: 5, unit: "changes", verb: "written",
                                cancelled: false, error: "The stick was removed."});
        tryCompare(findByObjectName(t.top.host, "summaryDialog"), "opened", true);
        wait(50);
        compare(findByObjectName(t.below.host, "summaryDialog").opened, false, "the page below says nothing");
        findByObjectName(t.top.host, "summaryDialog").close();
    }

    // The page in front hosts no session (a track's details over Browse):
    // the page below is the one left to say a refusal or a copy that fell
    // short, or nobody would.
    function test_aHiddenPageSpeaksWhenThePageInFrontHostsNone() {
        const t = makeStack(false);
        t.session.writeRefused("Not changed: Seabass is copying tracks to USB Stick A3 and writes one change at a time. "
                               + "Try again when the copy is done, or cancel the copy.");
        tryCompare(findByObjectName(t.below.host, "writingRefusedDialog"), "opened", true);
        findByObjectName(t.below.host, "writingRefusedDialog").close();
        t.session.saveFinished({passive: true, written: 2, total: 5, unit: "changes", verb: "written",
                                cancelled: false, error: "The stick was removed."});
        tryCompare(findByObjectName(t.below.host, "summaryDialog"), "opened", true);
        findByObjectName(t.below.host, "summaryDialog").close();
    }

    // Only playlist edits staged: the button names playlists, one or
    // several; anything else staged, or a page with a label of its own,
    // and it says what it said before.
    function test_theSaveButtonNamesPlaylistsWhenOnlyThoseAreStaged() {
        const t = makeHost();
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 2;
        const button = findByObjectName(t.host, "saveButton");
        const label = findByObjectName(t.host, "saveButtonLabel");
        compare(label.text, "Save");
        t.session.playlistsEdited = 1;
        compare(label.text, "Save Playlist");
        t.session.playlistsEdited = 2;
        compare(label.text, "Save Playlists");
        verify(button.ToolTip.text.indexOf("Save Playlists: 2 changes") === 0, button.ToolTip.text);
        t.session.playlistsEdited = 0;
        compare(label.text, "Save", "something besides playlists staged");
        t.session.playlistsEdited = 2;
        t.host.saveLabel = "Clean Up";
        compare(label.text, "Clean Up", "a page's own label stands");
    }

    // A session with `count` changes staged by Browse ("addcue"), on a
    // host that is Browse.
    function makeEditingHost(count) {
        const t = makeHost();
        t.host.feature = "addcue";
        t.session.editorOwner = "addcue";
        t.session.pendingDescriptions = ["Add to \"Peak\": One", "Add to \"Peak\": Two", "Create \"Fresh\"",
                                         "Delete \"Old\""].slice(0, count);
        t.session.pendingCount = count;
        t.session.dirty = true;
        t.session.state = "editing";
        return t;
    }

    // Cancel stands beside Save while this page's changes are staged, and
    // not while a save writes them, nothing is staged, or what is staged
    // is another page's.
    function test_theCancelButtonShowsBesideSave() {
        const t = makeHost();
        const cancel = findByObjectName(t.host, "cancelOverlayButton");
        const save = findByObjectName(t.host, "saveOverlay");
        verify(cancel !== null);
        compare(cancel.visible, false, "nothing staged");
        t.host.feature = "addcue";
        t.session.editorOwner = "addcue";
        t.session.pendingCount = 2;
        t.session.dirty = true;
        t.session.state = "editing";
        compare(save.visible, true);
        compare(cancel.visible, true);
        compare(cancel.ToolTip.text, "Discard the staged changes");
        const saveBox = save.mapToItem(t.host, 0, 0);
        const cancelBox = cancel.mapToItem(t.host, 0, 0);
        compare(Math.round(cancelBox.x + cancel.width + Theme.rowSpacing), Math.round(saveBox.x), "just left of Save");
        compare(Math.round(cancelBox.y + cancel.height / 2), Math.round(saveBox.y + save.height / 2), "on its middle");
        t.session.writing = true;
        t.session.state = "writing";
        compare(save.visible, true, "Save shows the write");
        compare(cancel.visible, false, "nothing to cancel while writing");
        t.session.writing = false;
        t.session.state = "editing";
        t.session.editorOwner = "sync";
        compare(cancel.visible, false, "another page's changes");
        t.session.editorOwner = "addcue";
        t.host.saveLabel = "Clean Up";
        compare(cancel.visible, true, "beside a page's own label too");
    }

    // Discard, in either question about the changes, discards them.
    function test_discardInEitherQuestion_data() {
        return [{tag: "leaving", leave: true, dialog: "unsavedDialog", button: "discardButton"},
                {tag: "discarding", leave: false, dialog: "discardDialog", button: "confirmDiscardButton"}];
    }
    function test_discardInEitherQuestion(data) {
        const t = makeEditingHost(3);
        let left = 0;
        if (data.leave) {
            t.host.requestLeave(() => left += 1);
        } else {
            t.host.requestDiscard();
        }
        const dialog = findByObjectName(t.host, data.dialog);
        tryCompare(dialog, "opened", true);
        mouseClick(findByObjectName(dialog.footer, data.button));
        compare(t.session.calls[t.session.calls.length - 1], "discard");
        compare(left, data.leave ? 1 : 0);
    }

    // One change staged goes at once: no question, nothing said after, and
    // leaving needs no dialog any more.
    function test_cancellingOneChangeDiscardsItAtOnce() {
        const t = makeEditingHost(1);
        const cancel = findByObjectName(t.host, "cancelOverlayButton");
        mouseClick(cancel);
        compare(t.session.calls[t.session.calls.length - 1], "discard");
        compare(findByObjectName(t.host, "discardDialog").opened, false, "not asked");
        compare(t.session.pendingCount, 0);
        compare(cancel.visible, false);
        compare(findByObjectName(t.host, "summaryDialog").opened, false, "nothing said");
        let left = 0;
        t.host.requestLeave(() => left++);
        compare(left, 1, "leaves at once");
        compare(findByObjectName(t.host, "unsavedDialog").opened, false);
    }

    // Several are asked about first, listed as the Save tooltip lists
    // them; Keep editing keeps them, Discard drops them all.
    function test_cancellingSeveralChangesAsksFirst() {
        const t = makeEditingHost(4);
        const cancel = findByObjectName(t.host, "cancelOverlayButton");
        const dialog = findByObjectName(t.host, "discardDialog");
        mouseClick(cancel);
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Discard 4 staged changes?");
        verify(dialog.detailText.indexOf("- Add to \"Peak\": One\n- Add to \"Peak\": Two\n- Create \"Fresh\"") === 0,
               dialog.detailText);
        verify(dialog.detailText.indexOf("- and 1 more") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("Delete") < 0, "three listed, not four");
        compare(t.session.calls.indexOf("discard"), -1, "nothing discarded before the answer");
        waitForRendering(t.host);
        saveScreenshot(t.host, "edit_mode_discard_dialog");
        findByObjectName(dialog, "keepEditingButton").clicked();
        tryCompare(dialog, "opened", false);
        // Gone, not just closing: a style's exit transition keeps the
        // modal's dimmer over the page until it ends.
        tryCompare(dialog, "visible", false);
        compare(t.session.calls.indexOf("discard"), -1, "kept");
        compare(t.session.pendingCount, 4);

        mouseClick(cancel);
        tryCompare(dialog, "opened", true);
        findByObjectName(dialog, "confirmDiscardButton").clicked();
        tryCompare(dialog, "opened", false);
        compare(t.session.calls[t.session.calls.length - 1], "discard");
        compare(t.session.pendingCount, 0);
        compare(cancel.visible, false);
        compare(findByObjectName(t.host, "summaryDialog").opened, false, "nothing said");
    }

    function test_lockRefusalOpensTheLockedDialog() {
        var t = makeHost();
        t.session.lockRefused({hostname: "studio", pid: 7, startedAtUtc: ""});
        var locked = findByObjectName(t.host, "lockedDialog");
        tryCompare(locked, "opened", true);
        findByObjectName(locked, "removeLockButton").clicked();
        tryCompare(locked, "opened", false);
        compare(t.registry.calls[t.registry.calls.length - 1], "removeLock:EB9F-F032");
    }

    // While writing, a leave waits for the save rather than being
    // dropped without a word: it goes once everything has landed.
    function test_writingLeavesOnceTheSaveLands() {
        var t = makeHost();
        t.session.writing = true;
        t.session.state = "writing";
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 0, "not while writing");
        compare(findByObjectName(t.host, "unsavedDialog").opened, false);
        t.session.writing = false;
        t.session.state = "idle";
        t.session.saveFinished({written: 2, total: 2, unit: "tracks", verb: "written", cancelled: false, error: ""});
        compare(left, 1, "left once the save landed");
    }

    // A page pushed over the asking one during a background save: the
    // save is said by the page in front, and the leave asked for before
    // is dropped, so a later save does not walk the stack on its own.
    function test_aLeaveIsDroppedWhenAPageIsPushedOverMeanwhile() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const registry = createTemporaryObject(registryComponent, testCase, {session: session});
        const view = createTemporaryObject(stackComponent, testCase);
        const asking = view.push(pageComponent, {registry: registry}, StackView.Immediate);
        const toast = createTemporaryObject(toastSinkComponent, testCase);
        findByObjectName(asking.host, "summaryDialog").toastSink = toast;
        session.writing = true;
        session.writingPassively = true;
        session.state = "writing";
        let left = 0;
        asking.host.requestLeave(function() { left++; });
        const over = view.push(pageComponent, {registry: registry}, StackView.Immediate);
        findByObjectName(over.host, "summaryDialog").toastSink = toast;
        tryCompare(asking, "visible", false);
        session.writing = false;
        session.writingPassively = false;
        session.state = "idle";
        session.saveFinished({passive: true, written: 2, total: 2, unit: "changes", verb: "written",
                              cancelled: false, error: ""});
        compare(left, 0, "not left while another page is in front");
        view.pop(StackView.Immediate);
        tryCompare(asking, "visible", true);
        const said = toast.count;
        session.saveFinished({written: 1, total: 1, unit: "tracks", verb: "written", cancelled: false, error: ""});
        tryVerify(() => toast.count > said, 2000, "the later save is said");
        wait(50);
        compare(left, 0, "a later save does not run the stale leave");
    }

    // A save that does not land keeps the page; its summary says why.
    function test_writingStaysWhenTheSaveDoesNotLand() {
        var t = makeHost();
        t.session.dirty = true;
        t.session.pendingCount = 3;
        t.session.writing = true;
        t.session.state = "writing";
        var left = 0;
        t.host.requestLeave(function() { left++; });
        t.session.writing = false;
        t.session.state = "editing";
        t.session.saveFinished({written: 2, total: 5, unit: "tracks", cancelled: true, error: ""});
        var summary = findByObjectName(t.host, "summaryDialog");
        tryCompare(summary, "opened", true);
        findByObjectName(summary, "okButton").clicked();
        tryCompare(summary, "opened", false);
        compare(left, 0, "the page stays");
        // A later save does not leave on its own: that leave is gone.
        t.session.dirty = false;
        t.session.pendingCount = 0;
        t.session.saveFinished({written: 3, total: 3, unit: "tracks", verb: "written", cancelled: false, error: ""});
        compare(left, 0);
    }

    // The last save to the stick did not finish (#48): the notice is on the
    // host, so it shows on every editing page, with the undo beside it.
    // With the rest of that save still pending, the button says it will
    // discard first, and does exactly that -- an undo throws nothing away
    // unasked, and the session itself refuses to undo while dirty.
    function test_anInterruptedSaveIsNoticedAndUndoneFromTheHost() {
        var t = makeHost();
        var host = t.host;
        var session = t.session;
        var banner = findByObjectName(host, "interruptedSaveBanner");
        compare(banner.visible, false);
        session.interruptedSave = true;
        tryCompare(banner, "visible", true);
        // No warning before the press any more (#413): the undo asks
        // about whatever it cannot prove is Seabass's own.
        const words = findByObjectName(host, "interruptedSaveText");
        verify(words.text.indexOf("If the stick was used in a player") < 0, words.text);
        // Also of one that finished, and of an undo, where the stick did
        // not take everything (#542).
        verify(words.text.startsWith("The last save may not be complete on this stick."), words.text);
        // The offer does not stay for ever (#418).
        const ends = "The next save that finishes ends this offer and keeps the stick as it is.";
        verify(words.text.endsWith(ends), words.text);
        var button = findByObjectName(host, "undoInterruptedSaveButton");
        compare(button.text, "Undo Last Save");
        button.clicked();
        compare(session.calls[session.calls.length - 1], "undoLastSave");

        session.dirty = true;
        session.pendingCount = 3;
        tryCompare(button, "text", "Discard and Undo Last Save");
        verify(words.text.endsWith(ends), words.text);
        button.clicked();
        compare(session.calls.slice(-2).join(","), "discard,undoLastSave");
        compare(session.dirty, false);
    }

    // #232 S5: after an interrupted save that left part of itself on the
    // stick, Save first puts that back, checks, then saves what is staged.
    // Every Save asks first, saying so; the banner offers it as Carry On,
    // with the same question. Nothing is written before the answer.
    function test_saveAfterAnInterruptedSaveAsksFirstAndIsOfferedAsCarryOn() {
        const t = makeEditingHost(2);
        const host = t.host;
        const session = t.session;
        session.interruptedSave = true;
        session.saveFinishesInterruptedFirst = true;
        const banner = findByObjectName(host, "interruptedSaveBanner");
        tryCompare(banner, "visible", true);
        compare(host.asksBeforeSave, true, "every Save asks first");
        compare(findByObjectName(host, "saveOverlay").asksFirst, true);
        const carryOn = findByObjectName(host, "carryOnSaveButton");
        verify(carryOn !== null);
        compare(carryOn.visible, true);
        // Here the next save puts that one back first.
        verify(findByObjectName(host, "interruptedSaveText").text.indexOf("ends this offer") < 0);
        const confirm = findByObjectName(host, "saveConfirmDialog");
        carryOn.clicked();
        tryVerify(() => confirm.opened, 5000, "Carry On asks first");
        verify(confirm.headline.indexOf("puts back what that save had written") >= 0, confirm.headline);
        verify(confirm.headline.indexOf("checks the stick") >= 0, confirm.headline);
        compare(session.calls.indexOf("save"), -1, "nothing is written before the answer");
        mouseClick(findChild(confirm, "confirmSaveButton"));
        tryCompare(confirm, "opened", false);
        compare(session.calls[session.calls.length - 1], "save");
        compare(session.calls[session.calls.length - 2], "confirmCarryOn", "the yes is given just before the save");

        // Changes another page staged are not this page's to carry on.
        session.editorOwner = "other";
        compare(carryOn.visible, false);
        compare(host.asksBeforeSave, false);
    }

    function test_closesTheSessionOnDestruction() {
        var session = createTemporaryObject(sessionComponent, testCase);
        var registry = createTemporaryObject(registryComponent, testCase, {session: session});
        var host = hostComponent.createObject(testCase, {registry: registry, libraryId: "EB9F-F032"});
        host.destroy();
        wait(50);
        compare(registry.calls[registry.calls.length - 1], "close:EB9F-F032");
    }

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }
}
