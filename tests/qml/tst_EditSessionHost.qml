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
            function save() { calls.push("save"); }
            function saveInBackground() { calls.push("saveInBackground"); }
            signal writeRefused(string message)
            function discard() { calls.push("discard"); dirty = false; pendingCount = 0; state = "idle"; }
            function undoLastSave() { calls.push("undoLastSave"); }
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
    }

    // Ctrl+S saves whenever the floating button would, and not otherwise
    // (Sebastian 2026-10-17: a staged edit should not need the mouse).
    function test_ctrlSSavesWhenTheButtonIsUp() {
        const t = makeHost();
        t.host.forceActiveFocus();
        const before = t.session.calls.length;
        keySequence(StandardKey.Save);
        compare(t.session.calls.length, before, "nothing staged: the key does nothing");
        t.session.dirty = true;
        t.session.state = "editing";
        t.session.pendingCount = 1;
        tryCompare(findByObjectName(t.host, "saveButton"), "enabled", true);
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
        t.host.forceActiveFocus();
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

    function test_writingIgnoresLeaveRequests() {
        var t = makeHost();
        t.session.writing = true;
        t.session.state = "writing";
        var left = 0;
        t.host.requestLeave(function() { left++; });
        compare(left, 0);
        compare(findByObjectName(t.host, "unsavedDialog").opened, false);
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
        var button = findByObjectName(host, "undoInterruptedSaveButton");
        compare(button.text, "Undo Last Save");
        button.clicked();
        compare(session.calls[session.calls.length - 1], "undoLastSave");

        session.dirty = true;
        session.pendingCount = 3;
        tryCompare(button, "text", "Discard and Undo Last Save");
        button.clicked();
        compare(session.calls.slice(-2).join(","), "discard,undoLastSave");
        compare(session.dirty, false);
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
