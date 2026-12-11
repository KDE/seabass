// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Window
import QtTest
import SeabassGui

// The clean-result toast in the real shape (#316): no injected toast sink,
// the popup or dialog sits in a page inside a Window, and the Window's
// sayDone (Main.qml's) is what says it. A Popup has no Window attached
// property of its own, so the first version of this looked the window up
// on the popup and found nothing: the toast never showed in the app, while
// every test that injected a sink passed.
TestCase {
    id: testCase
    name: "ToastInWindow"
    when: true

    Component {
        id: windowComponent
        Window {
            id: win
            width: 600
            height: 400
            visible: true
            property var said: []
            function sayDone(text) { said = said.concat([text]); }
            property alias popup: messagePopup
            property alias summary: summaryDialog
            Item {
                anchors.fill: parent
                MessagePopup { id: messagePopup }
                OperationSummaryDialog { id: summaryDialog }
            }
        }
    }

    Component {
        id: pageWindowComponent
        Window {
            width: 1000
            height: 800
            visible: true
            property var said: []
            // The popup to watch, and whether it was still open at the
            // moment each toast was said.
            property var watched: null
            property var openAtSay: []
            function sayDone(text) {
                openAtSay = openAtSay.concat([watched !== null && watched.opened]);
                said = said.concat([text]);
            }
        }
    }

    PlaybackController { id: realPlayback }

    Component {
        id: pageComponent
        LibraryConsistencyPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
            playbackController: realPlayback
        }
    }

    function makeWindow() {
        const win = createTemporaryObject(windowComponent, null);
        verify(win !== null);
        waitForRendering(win.contentItem);
        return win;
    }

    function test_aPlainSuccessIsAToastInTheWindow() {
        const win = makeWindow();
        win.popup.show("3 settings saved", false);
        compare(win.said.length, 1, "the window said it");
        compare(win.said[0], "3 settings saved");
        compare(win.popup.opened, false, "and no dialog waits for an OK");
    }

    function test_anErrorOrATitledMessageKeepsTheDialog() {
        const win = makeWindow();
        win.popup.show("It broke", true);
        tryCompare(win.popup, "opened", true);
        win.popup.close();
        win.popup.show("2 staged tracks were unstaged.", false, "Selection changed");
        tryCompare(win.popup, "opened", true);
        compare(win.said.length, 0);
    }

    function test_aCleanSummaryIsAToastInTheWindow() {
        const win = makeWindow();
        win.summary.show({written: 1, total: 1, unit: "tracks", verb: "repaired", cancelled: false, error: ""});
        compare(win.said.length, 1);
        compare(win.said[0], "1 track repaired");
        compare(win.summary.opened, false);
        win.summary.show({written: 2, total: 3, unit: "tracks", verb: "repaired", skipped: 1, cancelled: false, error: ""});
        tryCompare(win.summary, "opened", true);
        compare(win.said.length, 1, "a skip is read, not toasted");
    }

    // A merge that staged says so in the window's toast.
    function test_aMergeThatStagedIsAToastInTheWindow() {
        const win = createTemporaryObject(pageWindowComponent, null);
        verify(win !== null);
        const page = createTemporaryObject(pageComponent, win.contentItem);
        verify(page !== null);
        page.mergeDone("Staged 1 group. Press Save to clean it up on the stick.");
        compare(win.said.length, 1);
        compare(win.said[0], "Staged 1 group. Press Save to clean it up on the stick.");
    }

    // A detail line is something to read (what a backup did not keep, what
    // a created library left out): never only a toast, however clean the
    // count (#316 review).
    function test_aDetailLineKeepsTheDialog() {
        const win = makeWindow();
        win.summary.show({written: 4, total: 4, unit: "tracks", verb: "stored", cancelled: false, error: "",
                          detail: "The Engine library on this stick is Engine 1.x: its beat grids and waveforms are not backed up."});
        tryCompare(win.summary, "opened", true);
        compare(win.said.length, 0, "not toasted");
        const text = findChild(win.summary, "detailLabel").text;
        verify(text.indexOf("Engine 1.x") >= 0, text);
        win.summary.close();
        win.summary.show({written: 4, total: 4, unit: "tracks", verb: "stored", cancelled: false, error: ""});
        compare(win.said.length, 1, "no detail, a toast");
    }

    // The merge popup closes before the toast is said, and only a finished,
    // error-free status is a toast: driven through the page's own handler.
    function test_aMergeStatusIsAToastOnlyWhenSettled() {
        const win = createTemporaryObject(pageWindowComponent, null);
        const page = createTemporaryObject(pageComponent, win.contentItem);
        verify(page !== null);
        page.mergeStatusSettled("Staged 1 group.", "", false, false);
        compare(win.said.length, 0, "nothing opened, nothing said");
        const popup = findChild(page, "conflictResolvePopup");
        verify(popup !== null, "the merge popup exists");
        popup.open();
        tryCompare(popup, "opened", true);
        win.watched = popup;
        page.mergeStatusSettled("Staged 1 group.", "It broke", false, false);
        page.mergeStatusSettled("Staged 1 group.", "", true, false);
        page.mergeStatusSettled("", "", false, false);
        compare(win.said.length, 0);
        page.mergeStatusSettled("Staged 1 group.", "", false, false);
        compare(win.said.length, 1);
        compare(popup.opened, false, "closed first");
        compare(win.openAtSay.length, 1);
        compare(win.openAtSay[0], false, "the popup was already closed when the toast was said");
    }
}
