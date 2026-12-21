// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Metadata Backup's save, run for real against a fixture stick, checked for
// what the page says when it lands: a toast over the window, not a modal
// popup (#390). Its own file, so the tracks the save stores go into this
// entry's own SEABASS_HOME and no other case's seeded store.
TestCase {
    id: testCase
    name: "MetadataBackupSaveToast"
    width: 900
    height: 700
    visible: true
    when: windowShown

    AppSettingsController { id: realAppSettings }

    // A window with the sayDone the app's Main.qml has, so the page's
    // summary dialog finds its toast sink the way it does in the app.
    Component {
        id: toastWindowComponent
        ApplicationWindow {
            width: 900
            height: 700
            visible: true
            property var said: []
            function sayDone(text) { said.push(text); }
        }
    }

    Component {
        id: pageComponent
        MetadataBackupPage {
            width: 880
            height: 660
            stickLabel: "FIXTURE"
            rekordboxPath: "/nonexistent/FIXTURE/PIONEER"
            enginePath: "/nonexistent/FIXTURE/Engine Library"
            libraryId: ""
            appSettingsController: realAppSettings
        }
    }

    function fixture() {
        return decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // After a metadata backup is saved, the outcome is a toast over the
    // window, not a modal popup (#390). With the default preferences the
    // save leaves first-second cues out; that line rides the toast instead
    // of opening the dialog, which before the fix it did on every such save.
    function test_aSavedBackupIsSaidAsAToastNotAPopup() {
        const stick = stickFixture.stickCopy(fixture());
        verify(stick.length > 0, "the fixture copy must be made");
        const win = createTemporaryObject(toastWindowComponent, testCase);
        verify(win, "the window must build");
        const page = pageComponent.createObject(win.contentItem, {
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        });
        verify(page, "page did not instantiate");
        waitForRendering(page);
        const list = findChild(page, "proposalList");
        const progress = findChild(page, "progressReport");
        tryVerify(() => list !== null && list.count > 0 && !progress.visible, 60000, "the stick must be read");
        // Stage everything and save, through the page's own controls.
        const toolbar = findChild(page, "browseToolbar");
        verify(toolbar, "the toolbar");
        toolbar.selectAllRequested();
        const saveButton = findChild(page, "saveButton");
        verify(saveButton, "the save button");
        tryVerify(() => saveButton.enabled, 5000, "with everything staged, Save is enabled");
        saveButton.clicked();
        const dialog = findChild(page, "summaryDialog");
        verify(dialog, "the summary dialog");
        // The save worked: said as a toast, and no modal popup.
        tryVerify(() => win.said.length > 0, 30000, "the save's outcome is said");
        wait(500);
        compare(dialog.opened, false, "no modal popup after the backup was saved");
        compare(win.said.length, 1, "one toast, not more: " + JSON.stringify(win.said));
        verify(win.said[0].indexOf("tracks stored. ") > 0, win.said[0]);
        verify(win.said[0].indexOf("in the first second left out") > 0,
               "the first-second-cues line rides the toast as its own sentence: " + win.said[0]);
        // Let the re-read that follows the save finish, so nothing leaks.
        tryVerify(() => !progress.visible, 30000, "the re-read after the save is over");
    }
}
