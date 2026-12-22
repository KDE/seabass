// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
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
            property bool outdated: false
            property string errorMessage: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property int trackCount: 0
            property int checkedCount: 0
            property int brokenCount: broken.length
            property var unreadLibraries: []
            property var broken: []
            property var met: []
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
            function repairAnalyses(rekordboxPath, enginePath, files) {
                asked = asked.concat([[rekordboxPath, enginePath, files.join()]]);
                busy = true;
                return true;
            }
            function replaceUnreadableAnalyses() {
                asked = asked.concat(["replace"]);
                busy = true;
                return true;
            }
            function answer(analysed, unreadable, left) {
                lastReanalysis = {analysed: analysed, unreadableTracks: unreadable, leftAloneTracks: left};
                busy = false;
                reanalysisReady();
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
        // A bar that draws the style's own parts threw a TypeError for each
        // of them under Breeze, Plasma's style (#303).
        failOnWarning(/TypeError/);
        waitForRendering(page);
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

    // Those another task came across: repaired without a check of them all.
    function test_whatWasMetCanBeRepairedAtOnce() {
        const controller = createTemporaryObject(fakeController, testCase);
        const repairer = createTemporaryObject(fakeRepairer, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller,
            repairerForTesting: repairer, experimentalFeaturesEnabled: true});
        const button = findChild(page, "analysisFilesRepairButton");
        const said = findChild(page, "analysisFilesMet");
        verify(!button.visible && !said.visible);
        controller.met = [{title: "Met", artist: "", filePath: "/m.mp3", audioThere: true}];
        verify(said.visible && said.text.endsWith("There may be more. Check All Tracks finds them."));
        tryVerify(() => findChild(page, "analysisFilesState_0") !== null);
        compare(findChild(page, "analysisFilesState_0").text, "Its cue points could not be read.");
        compare(button.text, "Repair 1 Track...");
        button.clicked();
        compare(repairer.asked[0][2], "/m.mp3");
        repairer.answer(1, 0, []);

        // A check stopped before it came to them does not say none is broken.
        controller.trackCount = 1200;
        controller.checkedCount = 5;
        controller.stopped = true;
        controller.checked = true;
        compare(findChild(page, "analysisFilesSummary").text, "Stopped after 5 of 1200 tracks.");
        verify(said.visible);
        controller.stopped = false;

        // Beside an old list: only these, as the old ones may be mended.
        controller.broken = [{title: "Old", artist: "", filePath: "/o.mp3", audioThere: true,
                              files: [{name: "ANLZ0000.DAT", state: "damaged"}]}];
        controller.checked = true;
        compare(button.text, "Repair 2 Tracks...");
        controller.outdated = true;
        compare(button.text, "Repair 1 Track...");
        compare(findChild(page, "analysisFilesScanButton").text, "Check All Tracks");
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
        compare(repairer.asked[0], ["/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "/a.mp3"]);
        compare(button.text, "Cancel Repair");
        page.experimentalFeaturesEnabled = false;
        verify(button.enabled, "a run can be cancelled whatever was switched off since");
        button.clicked();
        compare(repairer.asked[1], "cancel");
        page.experimentalFeaturesEnabled = true;

        // The others first; then the question, about the unreadable ones.
        controller.broken = [damaged, gone, unreadable];
        button.clicked();
        compare(repairer.asked[2][2], "/a.mp3,/c.mp3");
        verify(!question.visible);
        const cannot = {name: "c.mp3", why: "cannot be read", unreadable: true, exportAgain: true};
        const late = {name: "d.mp3", why: "could not be decoded", unreadable: false};
        repairer.answer(1, 1, [cannot, late]);
        tryVerify(() => question.opened);
        compare(question.tracks, 1);
        question.reject();
        tryVerify(() => !question.visible);
        compare(repairer.asked.length, 3, "nothing more without a yes");
        verify(note.text.startsWith("New analysis files for 1 track are ready. Save writes them. Left as they are:\nc.mp3: "));
        verify(note.text.endsWith("Exporting a track from rekordbox again can bring a damaged or unreadable analysis file back."));
        const again = findChild(page, "analysisFilesRepairUnreadableButton");
        verify(again.visible);
        again.clicked();
        tryVerify(() => question.opened);
        question.accept();
        compare(repairer.asked[3], "replace");
        repairer.answer(1, 0, []);
        compare(note.text, "New analysis files for 2 tracks are ready. Save writes them. Left as they are:\n"
                + "d.mp3: could not be decoded", "no word of rekordbox, which cannot help here");
        verify(!again.visible);

        // Written to since: the list is old, and nothing is offered on it.
        controller.outdated = true;
        verify(!button.visible);
        verify(note.text.startsWith("The stick was written to since this check."));
        page.check();
        controller.busy = false;
        controller.outdated = false;
        compare(note.text, "");
    }

    // #387: a clean-up saving in the background on this page's stick does not
    // hold the page: a real click on Back leaves it at once, nothing staged.
    Component {
        id: stackComponent
        StackView { width: 1000; height: 800 }
    }
    function test_zBackLeavesAtOnceDuringABackgroundCleanUp() {
        const stick = stickFixture.stickCopy(decodeURIComponent(
            Qt.resolvedUrl("../fixtures/anonymized_library").toString().replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")));
        verify(stick.length > 0);
        const controller = createTemporaryObject(fakeController, testCase);
        const view = createTemporaryObject(stackComponent, testCase);
        view.push(pageComponent, {sharedController: controller, rekordboxPath: stick + "/PIONEER"}, StackView.Immediate);
        const page = view.push(pageComponent, {sharedController: controller, rekordboxPath: stick + "/PIONEER"},
                               StackView.Immediate);
        waitForRendering(page);
        const back = findChild(page, "backButton");
        verify(back !== null);
        verify(stickFixture.holdBackgroundSave(stick), "the clean-up is saving in the background");
        try {
            tryVerify(() => back.enabled, 5000, "Back is usable while it saves");
            compare(view.depth, 2);
            mouseClick(back);
            tryCompare(view, "depth", 1, 5000, "the click went back, with no answer to wait for");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }
}
