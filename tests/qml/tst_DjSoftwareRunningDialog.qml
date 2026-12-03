// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The process guard's modal, driven by a fake guard object: it opens
// exactly when the guard says blocking, names the app, tells the guard
// while it is up (so polling speeds up), and closes itself again. The
// fake's activityKind stands for what the real guard reads from the
// registry (EditSessionRegistry::holdingActivity): "staged" when the
// user's changes are staged, "operation" when only a write runs that
// staged nothing of the user's.
TestCase {
    id: testCase
    name: "DjSoftwareRunningDialog"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: guardComponent
        QtObject {
            property string conflictingSoftware: "rekordbox"
            property bool blocking: false
            property bool dialogOpen: false
            property string activityKind: "staged"
        }
    }

    // The real controller, for what it tells the dialog about the kind of
    // activity holding a library.
    Component {
        id: realGuardComponent
        DjSoftwareGuardController {}
    }

    Component {
        id: dialogComponent
        DjSoftwareRunningDialog {}
    }

    // A Dialog is a Popup (a QObject, no `children`): walk its contentItem.
    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = item.contentItem ? [item.contentItem] : [];
        var children = item.children ? item.children : [];
        for (var i = 0; i < children.length; ++i) kids.push(children[i]);
        for (var j = 0; j < kids.length; ++j) {
            var found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    function test_opensWhileBlockingAndClosesItself() {
        var guard = createTemporaryObject(guardComponent, testCase);
        var dialog = createTemporaryObject(dialogComponent, testCase, {guard: guard});
        verify(dialog !== null);
        compare(dialog.opened, false);
        compare(dialog.closePolicy, Popup.CloseOnEscape, "Esc is Cancel; a click outside is not");

        guard.blocking = true;
        tryCompare(dialog, "opened", true);
        tryCompare(guard, "dialogOpen", true);
        verify(dialog.title.indexOf("rekordbox") >= 0);
        var label = findByObjectName(dialog, "messageLabel");
        verify(label !== null);
        verify(label.text.indexOf("rekordbox is running. Please close it until your changes have been saved.") === 0);
        verify(label.text.indexOf("(You have been warned!)") > 0);
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(testCase);
            grabImage(testCase).save(screenshotDir + "/dj-software-running-dialog.png");
        }

        guard.blocking = false;
        tryCompare(dialog, "opened", false);
        tryCompare(guard, "dialogOpen", false);
    }

    function test_namesEngineDjToo() {
        var guard = createTemporaryObject(guardComponent, testCase, {conflictingSoftware: "Engine DJ", blocking: true});
        var dialog = createTemporaryObject(dialogComponent, testCase, {guard: guard});
        tryCompare(dialog, "opened", true);
        verify(findByObjectName(dialog, "messageLabel").text.indexOf("Engine DJ is running.") === 0);
        guard.blocking = false;
        tryCompare(dialog, "opened", false);
    }

    // A write that stages nothing of the user's (the Matching listen
    // pass, a stick backup, a clone) gets its own sentence: no talk of
    // changes not saved and data that may be lost, because there are
    // none of the user's here.
    function test_operationWritingByItselfHasItsOwnSentence() {
        const guard = createTemporaryObject(guardComponent, testCase, {blocking: true, activityKind: "operation"});
        const dialog = createTemporaryObject(dialogComponent, testCase, {guard: guard});
        tryCompare(dialog, "opened", true);
        const label = findByObjectName(dialog, "messageLabel");
        verify(label !== null);
        verify(label.text.indexOf("rekordbox is running. Please close it while Seabass writes to your USB stick") === 0,
               label.text);
        verify(label.text.indexOf("None of your changes are involved") > 0, label.text);
        verify(label.text.indexOf("have been saved") < 0, "no unsaved-changes wording: " + label.text);
        verify(label.text.indexOf("lose data") < 0, label.text);
        guard.blocking = false;
        tryCompare(dialog, "opened", false);
    }

    // The real guard tells the dialog which kind of activity holds a
    // library: a direct write held (a listen pass, a backup) is an
    // "operation", and let go it says nothing.
    function test_guardTellsTheKindOfActivity() {
        const guard = createTemporaryObject(realGuardComponent, testCase);
        compare(guard.activityKind, "", "nothing holds a library");
        verify(EditSessionRegistry.tryEnterDirectWrite("lib-dj-guard-operation", "T"), "held");
        tryCompare(guard, "activityKind", "operation");
        EditSessionRegistry.leaveDirectWrite("lib-dj-guard-operation");
        tryCompare(guard, "activityKind", "");
    }

    function footerButton(dialog, name) {
        var kids = dialog.footer ? dialog.footer.contentChildren : [];
        for (var i = 0; i < kids.length; ++i) {
            if (kids[i].objectName === name) return kids[i];
        }
        return null;
    }

    // Cancel puts it away for as long as that app keeps running; once the
    // app has gone and comes back, it warns again.
    function test_cancelPutsItAwayUntilTheAppComesBack() {
        var guard = createTemporaryObject(guardComponent, testCase, {blocking: true});
        var dialog = createTemporaryObject(dialogComponent, testCase, {guard: guard});
        tryCompare(dialog, "opened", true);
        var cancel = footerButton(dialog, "djGuardCancelButton");
        verify(cancel !== null, "a Cancel button");
        cancel.clicked();
        // Gone, not only closing: under a style whose dialog fades out
        // (org.kde.desktop), opened turns false when the fade starts and
        // closed(), which tells the guard, comes when it ends.
        tryCompare(dialog, "visible", false);
        compare(guard.dialogOpen, false, "the guard goes back to its slow poll");
        dialog.sync();
        wait(50);
        compare(dialog.opened, false, "still blocking, still put away");
        guard.blocking = false;
        guard.blocking = true;
        tryCompare(dialog, "opened", true, 2000, "the app came back: warned again");
        guard.blocking = false;
    }
}
