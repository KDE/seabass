// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtTest
import SeabassGui

// The window's one message card in the real window (#546): one host, in
// the window's content item under every dialog, standing above the bars at
// the window's foot (the background save bar and the player bar) and
// moving with them as they come and go.
TestCase {
    id: testCase
    name: "ToastHostWindow"
    width: 400
    height: 300
    visible: true
    when: windowShown

    readonly property string aFile: Qt.resolvedUrl("tst_ToastHostWindow.qml").toString()

    function makeWindow(w, h) {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {width: w || 1100, height: h || 760});
        verify(win !== null);
        waitForRendering(win.contentItem);
        return win;
    }

    function bottomOf(win, host) {
        const card = host.cardItem;
        return card.mapToItem(win.contentItem, 0, card.height).y;
    }
    function rightOf(win, host) {
        const card = host.cardItem;
        return card.mapToItem(win.contentItem, card.width, 0).x;
    }
    function topOf(win, item) {
        return item.mapToItem(win.contentItem, 0, 0).y;
    }

    // One host, in the content item: dialogs (in the overlay) are above it.
    function test_oneHostInTheContentItem() {
        const win = makeWindow();
        const host = findChild(win, "toastHost");
        verify(host !== null, "the window has its card");
        compare(host.parent, win.contentItem, "in the content item, so every dialog is above it");
        compare(findChild(win, "windowToast"), null, "and no second toast of its own");
        win.sayDone("3 tracks changed");
        compare(host.showing, true);
        compare(host.kind, "done", "a page's message is a done unless it says otherwise");
        compare(host.title, "3 tracks changed");
    }

    // Above the window's bottom with no bar, above the player bar, above
    // the background save bar over it; and it moves with them while up.
    function test_itStandsAboveBothBarsAndMovesWithThem() {
        const win = makeWindow();
        const host = findChild(win, "toastHost");
        const playerBar = findChild(win, "playerBar");
        const saveBar = findChild(win, "backgroundSaveBar");
        const margin = Theme.scaled(20);
        compare(playerBar.visible, false, "no track: no player bar");
        compare(saveBar.visible, false, "no save: no save bar");
        // Up for the whole test, however slow the machine.
        host.doneDuration = 600000;
        win.sayDone("3 tracks changed");
        tryCompare(host.cardItem, "opacity", 1, 3000);
        tryVerify(() => Math.abs(bottomOf(win, host) - (win.height - margin)) <= 1, 3000,
                  "above the window's bottom: " + bottomOf(win, host));
        verify(Math.abs(rightOf(win, host) - (win.width - margin)) <= 1, "20 from the right: " + rightOf(win, host));

        const player = playerBar.controller;
        player.load("rekordbox", "/lib", "a", aFile, "Track a", "Artist", "", []);
        tryCompare(playerBar, "visible", true, 5000, "a track loaded: the player bar is up");
        waitForPolish(playerBar);
        tryVerify(() => Math.abs(bottomOf(win, host) - (topOf(win, playerBar) - margin)) <= 1, 3000,
                  "it moved up over the player bar: card " + bottomOf(win, host) + ", bar " + topOf(win, playerBar));

        // The save bar, with a real save's row in it, over the player bar.
        const saveStick = controllerFixture.jobStick("SAVE");
        verify(stickFixture.holdBackgroundSave(saveStick), "a save runs in the background");
        try {
            tryCompare(saveBar, "visible", true, 5000, "the save bar is up");
            waitForPolish(saveBar);
            verify(topOf(win, saveBar) < topOf(win, playerBar), "the save bar is over the player bar");
            tryVerify(() => Math.abs(bottomOf(win, host) - (topOf(win, saveBar) - margin)) <= 1, 3000,
                      "and above both: card " + bottomOf(win, host) + ", save bar " + topOf(win, saveBar));
            verify(Math.abs(rightOf(win, host) - (win.width - margin)) <= 1, "still at the right");
            verify(saveBar.height < win.height / 4, "a bar, not the window: " + saveBar.height);
            wait(300);
            saveScreenshot(win.contentItem, "window_card_both_bars");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
        tryCompare(saveBar, "visible", false, 10000, "the save over, its bar goes");
        tryVerify(() => Math.abs(bottomOf(win, host) - (topOf(win, playerBar) - margin)) <= 1, 3000,
                  "down again once the save bar has gone: " + bottomOf(win, host));
        // Nothing unloads a track: the bar is put away as hasTrack would.
        player.stop();
        playerBar.visible = false;
        tryVerify(() => Math.abs(bottomOf(win, host) - (win.height - margin)) <= 1, 3000,
                  "and to the window's bottom with no bar: " + bottomOf(win, host));
    }

    // A task the pulled stick stopped runs again by itself: nothing is
    // asked of anyone, so it is a notice, not a warning (#546).
    function test_aTaskThatRunsAgainIsANotice() {
        const win = makeWindow();
        const host = findChild(win, "toastHost");
        EditSessionRegistry.taskRunsAgain("The backup stopped when the USB Stick was pulled out. It is back, so it runs again.");
        tryCompare(host, "showing", true, 3000);
        compare(host.kind, "info");
        compare(host.title, "The backup stopped when the USB Stick was pulled out. It is back, so it runs again.");
    }

    // A narrow window, as a tiling window manager may force it: the card is
    // held inside it, 20 px from both sides.
    function test_aNarrowWindow() {
        const win = makeWindow(1100, 600);
        win.minimumWidth = 0;
        win.width = 380;
        tryCompare(win.contentItem, "width", 380, 3000);
        const host = findChild(win, "toastHost");
        win.sayDone("USB Stick WHALESHARK is back. Your staged changes are still there.", {kind: "info"});
        tryCompare(host.cardItem, "opacity", 1, 3000);
        const margin = Theme.scaled(20);
        const left = host.cardItem.mapToItem(win.contentItem, 0, 0).x;
        verify(Math.abs(left - margin) <= 1 && Math.abs(rightOf(win, host) - (380 - margin)) <= 1,
               "inside the window: " + left + " to " + rightOf(win, host));
        compare(findChild(host.cardItem, "toastTitle").truncated, false, "nothing cut off");
        waitForRendering(win.contentItem);
        saveScreenshot(win.contentItem, "window_card_narrow");
    }

    // A mounted stick holds the path: the window's own lookup names it,
    // and a whole save says "Saved to <stick>" with its text under it.
    // "Your staged changes are still there" is untrue once the stick is
    // pulled again: the removed notice takes it off the card, up or
    // waiting (the notice holds the card, and Discard Changes may follow).
    function test_theStickBackNoticeGoesWhenTheStickIsPulledAgain() {
        const win = makeWindow();
        const host = findChild(win, "toastHost");
        const removed = findChild(win, "stickRemovedDialog");
        verify(removed !== null);
        const back = "USB Stick WS is back. Your staged changes are still there.";
        EditSessionRegistry.stickReturnedQuietly("WS", true);
        compare(host.title, back);
        removed.open();
        tryCompare(removed, "opened", true);
        verify(!(host.showing && host.title === back), "not up: " + host.showing + " " + host.title);
        removed.close();
        tryCompare(removed, "visible", false);

        host.clear();
        win.sayDone("The track stopped.", {kind: "warning"});
        EditSessionRegistry.stickReturnedQuietly("WS", true);
        compare(host.queue.length, 1, "it waits");
        removed.open();
        tryCompare(removed, "opened", true);
        compare(host.queue.length, 0, "nor waiting");
        compare(host.title, "The track stopped.", "what else is up stays");
        removed.close();
        tryCompare(removed, "visible", false);
        host.clear();
    }

    function test_aMountedStickIsNamed() {
        const win = makeWindow();
        const root = controllerFixture.jobStick("TOASTNAMED");
        const media = EditSessionRegistry.mediaController;
        controllerFixture.standInMountedStick(root, "WS_NAMED");
        try {
            media.detectNow();
            tryVerify(() => win.stickNameFor(root + "/PIONEER") === "WS_NAMED", 10000, "the stick is listed and named");
            compare(win.stickNameFor(root), "WS_NAMED", "its root too");
            compare(win.stickNameFor(root + "X/PIONEER"), "", "a path beside it is not on it");
            win.sayDone("3 tracks changed", {savedTo: root + "/PIONEER"});
            const host = findChild(win, "toastHost");
            compare(host.title, "Saved to WS_NAMED");
            compare(host.line, "3 tracks changed");
            tryCompare(host.cardItem, "opacity", 1, 3000, "and seen");
        } finally {
            controllerFixture.dropStandInSticks();
            media.detectNow();
        }
        tryVerify(() => win.stickNameFor(root + "/PIONEER") === "", 10000, "gone with the stick");
    }

    // "Saved to <stick>" only where a stick holds the path for certain: a
    // folder library is no stick, and a path nothing holds names nothing.
    function test_aFolderIsNoStick() {
        const win = makeWindow();
        compare(win.stickNameFor(""), "");
        compare(win.stickNameFor("/nowhere/PIONEER"), "", "nothing holds it");
        const folder = controllerFixture.jobStick("TOASTFOLDER");
        const media = EditSessionRegistry.mediaController;
        compare(media.openFolder(folder), "", "the folder is listed");
        try {
            compare(win.stickNameFor(folder + "/PIONEER"), "", "a folder library names no stick");
            win.sayDone("3 tracks changed", {savedTo: folder + "/PIONEER"});
            compare(findChild(win, "toastHost").title, "3 tracks changed", "so the text is the title");
        } finally {
            media.closeFolder(folder);
        }
    }

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }
}
