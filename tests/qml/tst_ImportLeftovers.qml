// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Library Health finds the files an interrupted import left in the
// stick's Contents folder (a whole copy waiting to be taken in, or a part
// of one), says what they are, and removes them in a save with Undo. A
// file of the user's beside them is never listed and never touched.
TestCase {
    id: testCase
    name: "ImportLeftovers"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: realControllerComponent
        LibraryConsistencyController {}
    }

    PlaybackController { id: realPlayback }

    property string pageStick: ""

    Component {
        id: hubComponent
        LibraryHealthHubPage {
            width: 980
            height: 760
            playbackController: realPlayback
            stickLabel: "TESTSTICK"
            rekordboxPath: testCase.pageStick + "/PIONEER"
            enginePath: testCase.pageStick + "/Engine Library"
        }
    }

    function cleanup() {
        stickFixture.setStickBytesAvailable(-1);
        EditSessionRegistry.discardAll();
    }

    // Built from character codes, so this file holds no dash literal.
    function noDashes(text) {
        return text.indexOf(String.fromCharCode(0x2014)) < 0 && text.indexOf("-".repeat(2)) < 0;
    }

    // A copy of the fixture with two leftovers and one file of the user's
    // whose name only looks like one.
    function plantedStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const folder = stick + "/Contents/Leftover";
        verify(stickFixture.makeDirectory(folder));
        verify(stickFixture.writeText(folder + "/a.mp3.seabass-import-ok", "whole copy"));
        verify(stickFixture.writeText(folder + "/b.flac.seabass-import-tmp", "part"));
        verify(stickFixture.writeText(folder + "/Own.seabass-import-ok.mp3", "the user's"));
        return {stick: stick, folder: folder};
    }

    function scanned(stick) {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.scan(stick + "/PIONEER", stick + "/Engine Library", "");
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        verify(controller.importLeftoversChecked, "the leftovers were looked for");
        compare(controller.importLeftoversError, "");
        return controller;
    }

    // The scan lists both, reads nothing it should not and changes
    // nothing; a save removes both and keeps the user's file; Undo puts
    // them back.
    function test_theRealControllerRemovesTheLeftoversAndUndoPutsThemBack() {
        const planted = plantedStick();
        const controller = scanned(planted.stick);
        compare(controller.importLeftoverCount, 2);
        const names = controller.importLeftovers.map((l) => String(l.name)).sort();
        compare(names, ["a.mp3", "b.flac"]);
        const whole = controller.importLeftovers.find((l) => l.name === "a.mp3");
        verify(whole.whole, "the waiting copy is whole");
        verify(!controller.importLeftovers.find((l) => l.name === "b.flac").whole, "the temp file is a part");
        verify(stickFixture.exists(planted.folder + "/a.mp3.seabass-import-ok"), "the scan only reads");
        verify(stickFixture.exists(planted.folder + "/b.flac.seabass-import-tmp"), "the scan only reads");

        controller.removeImportLeftovers();
        compare(controller.errorMessage, "");
        compare(controller.importLeftoverStagedCount, 2);
        verify(controller.importLeftovers.every((l) => l.staged));
        verify(noDashes(controller.statusMessage), controller.statusMessage);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(planted.stick + "/PIONEER"),
                                                       "TESTSTICK");
        verify(session !== null);
        compare(session.pendingCount, 2);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
        verify(!stickFixture.exists(planted.folder + "/a.mp3.seabass-import-ok"), "the waiting copy is gone");
        verify(!stickFixture.exists(planted.folder + "/b.flac.seabass-import-tmp"), "the part is gone");
        compare(stickFixture.readText(planted.folder + "/Own.seabass-import-ok.mp3"), "the user's",
                "the user's file is untouched");
        tryVerify(() => !controller.busy && controller.importLeftoversChecked && controller.importLeftoverCount === 0,
                  300000, "the check after the save finds none");

        tryVerify(() => controller.canUndo, 10000, "the save can be undone");
        controller.undoLastOperation();
        tryVerify(() => stickFixture.exists(planted.folder + "/a.mp3.seabass-import-ok")
                  && stickFixture.exists(planted.folder + "/b.flac.seabass-import-tmp"), 120000, "Undo puts both back");
        compare(stickFixture.readText(planted.folder + "/a.mp3.seabass-import-ok"), "whole copy");
    }

    // Staged, then kept: nothing is removed, and the session holds nothing.
    function test_keepingTheFilesUnstagesThem() {
        const planted = plantedStick();
        const controller = scanned(planted.stick);
        controller.removeImportLeftovers();
        compare(controller.importLeftoverStagedCount, 2);
        controller.unstageImportLeftovers();
        compare(controller.importLeftoverStagedCount, 0);
        verify(controller.importLeftovers.every((l) => !l.staged));
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(planted.stick + "/PIONEER"),
                                                       "TESTSTICK");
        compare(session.pendingCount, 0);
        verify(stickFixture.exists(planted.folder + "/a.mp3.seabass-import-ok"));
    }

    // The hub card says what the files are, why they are there and what
    // to do, names them, and its button stages and unstages the removal.
    function test_theHubCardSaysWhatWhyAndNext() {
        const planted = plantedStick();
        testCase.pageStick = planted.stick;
        const page = createTemporaryObject(hubComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy && controller.importLeftoversChecked, 300000, "the check finishes");
        const card = findChild(page, "importLeftoversCard");
        verify(card !== null);
        verify(card.visible);
        verify(card.summary.indexOf("a.mp3") >= 0 && card.summary.indexOf("b.flac") >= 0, card.summary);
        verify(card.summary.indexOf("did not finish") >= 0, card.summary);
        verify(card.summary.indexOf("import it again") >= 0, card.summary);
        // The space comes back only once the save's backup goes: say so.
        verify(card.summary.indexOf("free the space") < 0, card.summary);
        verify(card.summary.indexOf("backup") >= 0 && card.summary.indexOf("Free Up Space") >= 0, card.summary);
        verify(noDashes(card.summary), card.summary);
        compare(card.actionLabel, "Remove these files");
        card.actionRequested();
        compare(controller.importLeftoverStagedCount, 2);
        compare(card.actionLabel, "Keep these files");
        verify(card.summary.indexOf("press Save") >= 0, card.summary);
        verify(noDashes(card.summary), card.summary);
        card.actionRequested();
        compare(controller.importLeftoverStagedCount, 0);
        compare(card.actionLabel, "Remove these files");
    }

    // A stick without room for the backup a removal keeps: nothing is
    // staged, and the page says what happened, why, and what to do.
    function test_noRoomForTheBackupStagesNothing() {
        const planted = plantedStick();
        const controller = scanned(planted.stick);
        stickFixture.setStickBytesAvailable(4);
        controller.removeImportLeftovers();
        compare(controller.importLeftoverStagedCount, 0);
        const message = controller.errorMessage;
        verify(message.indexOf("did not stage") >= 0, message);
        verify(message.indexOf("backup") >= 0, message);
        verify(message.indexOf("Free Up Space") >= 0, message);
        verify(noDashes(message), message);
        stickFixture.setStickBytesAvailable(-1);
        controller.removeImportLeftovers();
        compare(controller.importLeftoverStagedCount, 2);
        compare(controller.errorMessage, "");
    }

    // A part of a copy is never taken by a new import, so the card tells
    // whole copies from parts, and names a copy ahead's temporary file
    // ("x.mp3.seabass-import-ok.seabass-import-tmp") by its track.
    function test_partsAreToldFromWholeCopies() {
        const planted = plantedStick();
        verify(stickFixture.writeText(planted.folder + "/c.mp3.seabass-import-ok.seabass-import-tmp", "part"));
        testCase.pageStick = planted.stick;
        const page = createTemporaryObject(hubComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy && controller.importLeftoversChecked, 300000, "the check finishes");
        compare(controller.importLeftovers.map((l) => String(l.name)).sort(), ["a.mp3", "b.flac", "c.mp3"]);
        const card = findChild(page, "importLeftoversCard");
        verify(card.summary.indexOf("One is a finished copy") >= 0, card.summary);
        verify(card.summary.indexOf("2 are only part of a track") >= 0, card.summary);
        verify(noDashes(card.summary), card.summary);
    }

    // Only parts: nothing to import again.
    function test_onlyPartsSayNothingOfImportingAgain() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        const folder = stick + "/Contents/Leftover";
        verify(stickFixture.makeDirectory(folder));
        verify(stickFixture.writeText(folder + "/b.flac.seabass-import-tmp", "part"));
        testCase.pageStick = stick;
        const page = createTemporaryObject(hubComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy && controller.importLeftoversChecked, 300000, "the check finishes");
        const card = findChild(page, "importLeftoversCard");
        verify(card.summary.indexOf("import it again") < 0, card.summary);
        verify(card.summary.indexOf("only part of a track") >= 0, card.summary);
    }
}
