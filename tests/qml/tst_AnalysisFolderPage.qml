// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Library Health's page for analysis in the wrong folder (#551), driven by
// a stand-in controller: a track rekordbox put there, one Seabass made and
// one only OneLibrary lists, ticked as the controller ticks them.
TestCase {
    id: testCase
    name: "AnalysisFolderPage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    Component {
        id: controllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool stickReadOnly: false
            property string analysisFolderError: ""
            property var analysisFolders: [
                {key: "one", title: "One", artist: "Someone", path: "/Contents/A/One.mp3",
                 folder: "/PIONEER/USBANLZ/P001/00000001", rekordboxOwn: true, ticked: false, staged: false},
                {key: "two", title: "", artist: "", path: "/Contents/A/Two.mp3",
                 folder: "/PIONEER/USBANLZ/P002/00000002", rekordboxOwn: false, ticked: true, staged: false},
                {key: "three", title: "Three", artist: "", path: "/Contents/A/Three.mp3",
                 folder: "/PIONEER/USBANLZ/P003/00000003", rekordboxOwn: false, ticked: false, staged: false}]
            property int analysisFolderTickedCount: analysisFolders.filter(t => t.ticked).length
            property int analysisFolderStagedCount: analysisFolders.filter(t => t.staged).length
            property var calls: []
            function setAnalysisFolderTicked(key, ticked) {
                calls.push("tick " + key + " " + ticked);
                analysisFolders = analysisFolders.map(
                    t => t.key === key ? Object.assign({}, t, {ticked: ticked, staged: ticked}) : t);
            }
            function stageTickedAnalysisFolders() {
                calls.push("stage ticked");
                analysisFolders = analysisFolders.map(t => Object.assign({}, t, {staged: t.ticked}));
            }
            property string errorMessage: ""
            property string statusMessage: ""
            property string scanningFormat: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property bool scanCancellable: false
            signal scanCancelled()
            function scan(a, b, c) {}
            function cancelScan() {}
            function undoLastOperation() {}
        }
    }

    Component {
        id: pageComponent
        AnalysisFolderPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
        }
    }

    function makePage(props) {
        const controller = createTemporaryObject(controllerComponent, testCase, props || {});
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        return {page: page, controller: controller};
    }

    function test_whatTheRowsSay() {
        const t = makePage();
        compare(findChild(t.page, "title_one").text, "One");
        compare(findChild(t.page, "title_two").text, "Two.mp3", "no title: the file name");
        compare(findChild(t.page, "folder_one").text, "Analysis now in /PIONEER/USBANLZ/P001/00000001");
        verify(findChild(t.page, "rekordbox_one").visible);
        compare(findChild(t.page, "rekordbox_one").text, "rekordbox put it there");
        verify(!findChild(t.page, "rekordbox_two").visible);
        verify(!/[\u2013\u2014]|--/.test(findChild(t.page, "analysisFolderSummary").text), "no dashes on screen");
    }

    function test_theBoxesShowTheControllersTicks() {
        const t = makePage();
        compare(findChild(t.page, "pick_one").checked, false);
        compare(findChild(t.page, "pick_two").checked, true);
        compare(findChild(t.page, "pick_three").checked, false);
    }

    function test_tickingAndStagingAskTheController() {
        const t = makePage();
        const button = findChild(t.page, "stageTickedButton");
        verify(button.visible, "a default tick is not yet staged");
        mouseClick(button);
        compare(t.controller.calls, ["stage ticked"]);
        verify(!button.visible);
        // The rows move up into the button's place: click once they are there.
        waitForPolish(t.page.Window.window);
        waitForRendering(t.page);
        mouseClick(findChild(t.page, "pick_one"));
        compare(t.controller.calls[1], "tick one true");
        tryVerify(() => findChild(t.page, "pick_one").checked);
        waitForPolish(t.page.Window.window);
        waitForRendering(t.page);
        mouseClick(findChild(t.page, "pick_two"));
        compare(t.controller.calls[2], "tick two false");
    }

    // A tick replaces the whole list; the reader stays where they were.
    function test_aTickKeepsThePlaceInALongList() {
        const t = makePage();
        t.controller.analysisFolders = Array.from({length: 60}, (unused, i) => ({
            key: "k" + i, title: "Song " + i, artist: "", path: "/Contents/" + i + ".mp3",
            folder: "/PIONEER/USBANLZ/P001/" + i, rekordboxOwn: false, ticked: false, staged: false}));
        const view = findChild(t.page, "analysisFolderView");
        waitForPolish(t.page.Window.window);
        tryVerify(() => view.contentHeight > view.height);
        view.contentY = 600;
        t.controller.setAnalysisFolderTicked("k12", true);
        waitForPolish(t.page.Window.window);
        waitForRendering(t.page);
        compare(view.contentY, 600);
    }

    function test_aReadOnlyStickTakesNoTicks() {
        const t = makePage({stickReadOnly: true});
        verify(!findChild(t.page, "pick_one").enabled);
        verify(!findChild(t.page, "stageTickedButton").enabled);
    }
}
