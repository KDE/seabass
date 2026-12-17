// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The page for broken analysis files (#363): nothing runs until the button
// is pressed, the same button stops it, and a stopped check says so.
TestCase {
    id: testCase
    name: "AnalysisFilesPage"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: fakeController
        QtObject {
            property bool busy: false
            property bool checked: false
            property bool stopped: false
            property string errorMessage: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property int trackCount: 0
            property int checkedCount: 0
            property int brokenCount: broken.length
            property var unreadLibraries: []
            property var broken: []
            property var asked: []
            function scan(path) {
                asked = asked.concat([path]);
                busy = true;
            }
            function stop() {
                asked = asked.concat(["stop"]);
            }
        }
    }
    Component {
        id: pageComponent
        AnalysisFilesPage {
            width: testCase.width
            height: testCase.height
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
        }
    }

    function test_theCheckIsStartedAndStoppedByHand() {
        const controller = createTemporaryObject(fakeController, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        const button = findChild(page, "analysisFilesScanButton");
        const summary = findChild(page, "analysisFilesSummary");
        compare(controller.asked.length, 0);
        compare(button.text, "Check All Tracks");
        verify(!summary.visible);
        button.clicked();
        compare(controller.asked, ["/nonexistent/TESTSTICK/PIONEER"]);
        compare(button.text, "Stop");
        verify(findChild(page, "analysisFilesProgress").visible);
        button.clicked();
        compare(controller.asked[1], "stop");

        controller.trackCount = 1200;
        controller.checkedCount = 300;
        controller.stopped = true;
        controller.broken = [
            {title: "One", artist: "Somebody", filePath: "/a.mp3", audioThere: true,
             files: [{name: "ANLZ0000.DAT", state: "missing"}, {name: "ANLZ0000.EXT", state: "unreadable"}]},
            {title: "Two", artist: "", filePath: "/b.mp3", audioThere: false, files: [{name: "ANLZ0000.DAT", state: "damaged"}]},
        ];
        controller.unreadLibraries = ["OneLibrary"];
        controller.checked = true;
        controller.busy = false;
        compare(button.text, "Check Again");
        compare(summary.text, "Stopped after 300 of 1200 tracks. 2 have broken analysis files. OneLibrary could not be read, "
                + "so its tracks were not checked.");
        tryVerify(() => findChild(page, "analysisFilesState_1") !== null);
        compare(findChild(page, "analysisFilesState_0").text, "ANLZ0000.DAT is missing, ANLZ0000.EXT cannot be read.");
        compare(findChild(page, "analysisFilesState_1").text,
                "ANLZ0000.DAT is damaged. Its audio file is not on the stick either.");

        controller.stopped = false;
        controller.unreadLibraries = [];
        controller.broken = [];
        compare(summary.text, "1200 tracks checked. No broken analysis files found.");
    }
}
