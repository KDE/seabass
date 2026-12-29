// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Library Health's page for analysis in the wrong folder (#551), driven by
// a stand-in controller: a track rekordbox put there, two Seabass made (one
// free, one a conflict), one only OneLibrary lists and one left as it is.
// A tick is the staging; nothing is ticked when the page opens.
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
            property bool analysisFoldersLooked: false
            property var places: ({one: "free", two: "free", conflict: "conflict", three: "free", kept: "kept"})
            property var analysisFolders: [
                {key: "one", title: "One", artist: "Someone", path: "/Contents/A/One.mp3",
                 folder: "/PIONEER/USBANLZ/P001/00000001", rekordboxOwn: true, seabassMade: false},
                {key: "two", title: "", artist: "", path: "/Contents/A/Two.mp3",
                 folder: "/PIONEER/USBANLZ/P002/00000002", rekordboxOwn: false, seabassMade: true},
                {key: "conflict", title: "Clash", artist: "", path: "/Contents/A/Clash.mp3",
                 folder: "/PIONEER/USBANLZ/P004/00000004", rekordboxOwn: false, seabassMade: true},
                {key: "three", title: "Three", artist: "", path: "/Contents/A/Three.mp3",
                 folder: "/PIONEER/USBANLZ/P003/00000003", rekordboxOwn: false, seabassMade: false},
                {key: "kept", title: "Kept", artist: "", path: "/Contents/A/Kept.mp3",
                 folder: "/PIONEER/USBANLZ/P005/00000005", rekordboxOwn: false, seabassMade: true}
            ].map(t => Object.assign({ticked: false, staged: false, place: "", ourCues: "", theirCues: "", why: "", differs: ""}, t))
            readonly property var movable: ["free", "player", "same"]
            property int analysisFolderSeabassMadeCount: analysisFoldersLooked
                ? analysisFolders.filter(t => t.seabassMade && movable.includes(t.place)).length : 0
            property bool analysisFolderSeabassMadeStaged: analysisFolderSeabassMadeCount > 0
                && analysisFolders.every(t => !(t.seabassMade && movable.includes(t.place)) || t.staged)
            property var calls: []
            function lookAtAnalysisFolders() {
                calls.push("look");
            }
            function stopLookingAtAnalysisFolders() {}
            function finishLook() {
                analysisFolders = analysisFolders.map(t => Object.assign({}, t, {
                    place: places[t.key], ourCues: "2 hot", theirCues: places[t.key] === "conflict" ? "3 hot" : "",
                    why: places[t.key] === "kept" ? "a player's cue list that does not decode" : "",
                    differs: places[t.key] === "conflict"
                        ? "the beat grid; the cue points (hot cue B is at 0:12.0 in the one the library names, at 0:14.5 in the other)"
                        : ""}));
                analysisFoldersLooked = true;
            }
            function setAnalysisFolderTicked(key, ticked) {
                calls.push("tick " + key + " " + ticked);
                analysisFolders = analysisFolders.map(
                    t => t.key === key ? Object.assign({}, t, {ticked: ticked, staged: ticked}) : t);
            }
            function setAllSeabassMadeAnalysisFolders(ticked) {
                calls.push("all " + ticked);
                analysisFolders = analysisFolders.map(t => t.seabassMade && movable.includes(t.place)
                    ? Object.assign({}, t, {ticked: ticked, staged: ticked}) : t);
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
        compare(t.controller.calls, ["look"], "the page asks for the folders when it opens");
        compare(findChild(t.page, "title_one").text, "One");
        compare(findChild(t.page, "title_two").text, "Two.mp3", "no title: the file name");
        compare(findChild(t.page, "folder_one").text, "Analysis now in /PIONEER/USBANLZ/P001/00000001");
        verify(findChild(t.page, "rekordbox_one").visible);
        compare(findChild(t.page, "rekordbox_one").text, "rekordbox put it there");
        verify(!findChild(t.page, "rekordbox_two").visible);
        compare(findChild(t.page, "place_two").text, "Looking at the folder its path gives…");
        t.controller.finishLook();
        verify(!findChild(t.page, "place_two").visible, "a free place needs no word");
        const conflict = findChild(t.page, "place_conflict").text;
        verify(conflict.includes("the beat grid") && conflict.includes("hot cue B is at 0:12.0"),
               "what differs, by part and by pad: " + conflict);
        verify(conflict.includes("Undo Last Save brings it back"), conflict);
        compare(findChild(t.page, "place_kept").text, "Left as it is: a player's cue list that does not decode");
        for (const name of ["analysisFolderSummary", "place_conflict", "place_kept", "allSeabassMade"]) {
            const item = findChild(t.page, name);
            verify(!/[\u2013\u2014]|--/.test(item.text), "no dashes on screen: " + name);
        }
    }

    function test_nothingTickedWhenThePageOpens() {
        const t = makePage();
        t.controller.finishLook();
        for (const key of ["one", "two", "conflict", "three", "kept"]) {
            compare(findChild(t.page, "pick_" + key).checked, false, key);
        }
        verify(!findChild(t.page, "allSeabassMade").checked);
        verify(t.controller.calls.every(c => c === "look"), "opening the page stages nothing");
    }

    function test_allThatSeabassMadeTakesOnlyThose() {
        const t = makePage();
        const all = findChild(t.page, "allSeabassMade");
        verify(!all.enabled, "not before the folders were looked at");
        t.controller.finishLook();
        compare(all.text, "All that Seabass made (1)");
        verify(all.enabled);
        mouseClick(all);
        compare(t.controller.calls[1], "all true");
        tryVerify(() => findChild(t.page, "pick_two").checked);
        verify(all.checked);
        verify(!findChild(t.page, "pick_one").checked, "never rekordbox's");
        verify(!findChild(t.page, "pick_conflict").checked, "never a conflict");
        verify(!findChild(t.page, "pick_three").checked && !findChild(t.page, "pick_kept").checked);
        mouseClick(all);
        compare(t.controller.calls[2], "all false");
        tryVerify(() => !findChild(t.page, "pick_two").checked);
    }

    function test_aTickIsTheStaging() {
        const t = makePage();
        t.controller.finishLook();
        waitForPolish(t.page.Window.window);
        waitForRendering(t.page);
        mouseClick(findChild(t.page, "pick_conflict"));
        compare(t.controller.calls[1], "tick conflict true");
        tryVerify(() => findChild(t.page, "pick_conflict").checked);
        // The list was replaced: click once the rows are in place again.
        waitForPolish(t.page.Window.window);
        waitForRendering(t.page);
        mouseClick(findChild(t.page, "pick_one"));
        compare(t.controller.calls[2], "tick one true");
        verify(!findChild(t.page, "pick_kept").enabled, "a row left as it is cannot be ticked");
    }

    // A tick replaces the whole list; the reader stays where they were.
    function test_aTickKeepsThePlaceInALongList() {
        const t = makePage();
        t.controller.analysisFolders = Array.from({length: 60}, (unused, i) => ({
            key: "k" + i, title: "Song " + i, artist: "", path: "/Contents/" + i + ".mp3",
            folder: "/PIONEER/USBANLZ/P001/" + i, rekordboxOwn: false, seabassMade: true, ticked: false, staged: false,
            place: "free", ourCues: "", theirCues: "", why: ""}));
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
        t.controller.finishLook();
        verify(!findChild(t.page, "pick_two").enabled);
        verify(!findChild(t.page, "allSeabassMade").enabled);
    }
}
