// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Library Health's page for names with an accent stored another way (#501),
// driven by a stand-in controller: a sure one, one to confirm, and one that
// cannot be put right.
TestCase {
    id: testCase
    name: "AccentNamesPage"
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
            property string accentNamesError: ""
            property var accentNames: [
                {expectedPath: "/S/Contents/A/One.mp3", title: "One", artist: "Someone", libraries: "OneLibrary, Engine",
                 file: "/S/Contents/B/One.mp3", reason: "the same name, size and title", whyNot: "", whatNext: "", onlyDeviceLibrary: false,
                 fileTitle: "One", fileArtist: "Someone", sizes: "", difference: "", oneClick: true,
                 oneToConfirm: false, staysInDeviceLibrary: true, staged: false},
                {expectedPath: "/S/Contents/A/Two.mp3", title: "Two", artist: "", libraries: "Engine",
                 file: "/S/Contents/B/Two.mp3", reason: "the same name, but the library stores another size", whyNot: "",
                 whatNext: "", onlyDeviceLibrary: false, fileTitle: "Two and a Half", fileArtist: "Nobody",
                 sizes: "Engine has 5.0 MB, the file has 6.0 MB.", difference: "A letter is a capital in one name.",
                 oneClick: false, oneToConfirm: true, staysInDeviceLibrary: false, staged: false},
                {expectedPath: "/S/Contents/A/Three.mp3", title: "", artist: "", libraries: "DeviceLibrary", file: "",
                 reason: "", whyNot: "DeviceLibrary can't store another path for a track that is in it",
                 whatNext: "Load it once.", onlyDeviceLibrary: true, fileTitle: "", fileArtist: "", sizes: "",
                 difference: "", oneClick: false,
                 oneToConfirm: false, staysInDeviceLibrary: false, staged: false}]
            property int unstagedAccentNameOneClickCount: accentNames.filter(n => n.oneClick && !n.staged).length
            property int accentNameStagedCount: accentNames.filter(n => n.staged).length
            property var calls: []
            function restage(wanted, staged) {
                accentNames = accentNames.map(n => wanted(n) ? Object.assign({}, n, {staged: staged}) : n);
            }
            function putAccentRight(path) {
                calls.push("fix " + path);
                restage(n => n.expectedPath === path, true);
            }
            function putAllAccentsRight() {
                calls.push("fix all");
                restage(n => n.oneClick, true);
            }
            function unstageAccentName(path) {
                calls.push("unstage " + path);
                restage(n => n.expectedPath === path, false);
            }
            function unstageAccentNames() {
                calls.push("unstage all");
                restage(() => true, false);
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
        AccentNamesPage {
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

    function stateOf(page, name) {
        return findChild(page, "state_/S/Contents/A/" + name + ".mp3").text;
    }

    function test_whatEachNameSays() {
        const t = makePage();
        compare(stateOf(t.page, "One"),
                "The file is there, with the same name, size and title. DeviceLibrary can't store the new name and stays as it is: "
                + "a player that only reads DeviceLibrary may still not find the file.");
        verify(stateOf(t.page, "Two").startsWith("Probably the file: "), stateOf(t.page, "Two"));
        compare(stateOf(t.page, "Three"),
                "Stays as it is: DeviceLibrary can't store another path for a track that is in it. Load it once.");
        verify(!findChild(t.page, "fix_/S/Contents/A/Three.mp3").visible, "and has no button");
        const summary = findChild(t.page, "accentNamesSummary").text;
        verify(summary.endsWith("The files aren't changed."), summary);
        verify(!/[\u2013\u2014]|--/.test(summary + stateOf(t.page, "One") + stateOf(t.page, "Two")), "no dashes on screen");
    }

    function test_fixAllTakesOnlyTheSureOnes() {
        const t = makePage();
        const all = findChild(t.page, "putAllRightButton");
        compare(all.text, "Fix All");
        all.clicked();
        compare(t.controller.calls, ["fix all"]);
        verify(stateOf(t.page, "One").startsWith("Staged: "), stateOf(t.page, "One"));
        verify(!stateOf(t.page, "Two").startsWith("Staged: "), stateOf(t.page, "Two"));
        compare(all.text, "Unstage All");
        all.clicked();
        compare(t.controller.calls, ["fix all", "unstage all"]);
        tryCompare(all, "text", "Fix All");
    }

    function test_oneThatIsNotSureIsAskedAbout() {
        const t = makePage();
        const two = findChild(t.page, "fix_/S/Contents/A/Two.mp3");
        two.clicked();
        const dialog = findChild(t.page, "confirmAccentDialog");
        tryCompare(dialog, "visible", true);
        verify(dialog.headline.includes("another size"), dialog.headline);
        for (const said of ["In the library: \"Two\", /S/Contents/A/Two.mp3", "\"Two and a Half\" by Nobody, /S/Contents/B/Two.mp3",
                            "A letter is a capital in one name. Engine has 5.0 MB, the file has 6.0 MB."]) {
            verify(dialog.detailText.includes(said), dialog.detailText);
        }
        verify(!/[\u2013\u2014]|--/.test(dialog.detailText), "no dashes on screen");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.page.Window.contentItem).save(screenshotDir + "/accent-names-question.png");
        }
        findChild(dialog, "rejectButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(t.controller.calls, [], "no means no");
        two.clicked();
        tryCompare(dialog, "visible", true);
        findChild(dialog, "acceptButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(t.controller.calls, ["fix /S/Contents/A/Two.mp3"]);
        tryCompare(findChild(t.page, "fix_/S/Contents/A/Two.mp3"), "text", "Unstage");
    }

    function test_nothingCanBeStagedOnAReadOnlyStick() {
        const t = makePage({stickReadOnly: true});
        verify(!findChild(t.page, "putAllRightButton").enabled);
        verify(!findChild(t.page, "fix_/S/Contents/A/One.mp3").enabled);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.page).save(screenshotDir + "/accent-names-page.png");
        }
    }
}
