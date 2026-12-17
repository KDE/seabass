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
        id: fakeRepairer
        QtObject {
            property bool busy: false
            property string errorMessage: ""
            property real progressFraction: 0
            property var lastReanalysis: ({})
            property var asked: []
            signal reanalysisReady()
            function repairAnalyses(rekordboxPath, enginePath, files, replaceUnreadable) {
                asked = asked.concat([[rekordboxPath, enginePath, files.join(), replaceUnreadable]]);
                busy = true;
                return true;
            }
            function cancel() {
                asked = asked.concat(["cancel"]);
                busy = false;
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

    function test_repairTakesTheTracksWithAudioAndAsksAboutUnreadableFiles() {
        const controller = createTemporaryObject(fakeController, testCase);
        const repairer = createTemporaryObject(fakeRepairer, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller,
            repairerForTesting: repairer, enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        const button = findChild(page, "analysisFilesRepairButton");
        const note = findChild(page, "analysisFilesRepairNote");
        const question = findChild(page, "analysisFilesReplaceDialog");
        verify(!button.visible);
        const damaged = {title: "One", artist: "", filePath: "/a.mp3", audioThere: true,
                         files: [{name: "ANLZ0000.DAT", state: "damaged"}]};
        const gone = {title: "Two", artist: "", filePath: "/b.mp3", audioThere: false,
                      files: [{name: "ANLZ0000.DAT", state: "missing"}]};
        const unreadable = {title: "Three", artist: "", filePath: "/c.mp3", audioThere: true,
                            files: [{name: "ANLZ0000.EXT", state: "unreadable"}]};
        controller.broken = [gone];
        controller.checked = true;
        verify(!button.visible, "nothing to make a new one from");
        controller.broken = [damaged, gone];
        verify(button.visible);
        verify(!button.enabled);
        verify(note.text.indexOf("Preferences") > 0);
        page.experimentalFeaturesEnabled = true;
        verify(button.enabled);
        compare(note.text, "");
        compare(button.text, "Repair 1 Track...");
        button.clicked();
        compare(repairer.asked[0], ["/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "/a.mp3", false]);
        compare(button.text, "Cancel Repair");
        button.clicked();
        compare(repairer.asked[1], "cancel");

        controller.broken = [damaged, gone, unreadable];
        button.clicked();
        tryVerify(() => question.opened);
        compare(repairer.asked.length, 2, "nothing before the answer");
        compare(question.tracks, 1);
        question.reject();
        tryVerify(() => !question.visible);
        compare(repairer.asked.length, 2);
        button.clicked();
        tryVerify(() => question.opened);
        question.accept();
        compare(repairer.asked[2][2], "/a.mp3,/c.mp3");
        compare(repairer.asked[2][3], true);
        repairer.lastReanalysis = {analysed: 1, leftAloneTracks: [{name: "c.mp3", why: "could not be decoded"}]};
        repairer.busy = false;
        repairer.reanalysisReady();
        compare(note.text, "New analysis files for 1 track are ready. Save writes them.\nc.mp3: could not be decoded");
        page.check();
        compare(note.text, "");
    }
}
