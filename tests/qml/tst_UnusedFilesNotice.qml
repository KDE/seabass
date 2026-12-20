// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The notice that says how many analysis, artwork and leftover files no
// library on the stick uses (#385): the count first, then the size; a
// refusal in place of any number; and, with a real controller on a stick
// copy, what it finds there and what makes it offer nothing.
TestCase {
    id: testCase
    name: "UnusedFilesNotice"
    width: 900
    height: 400
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: noticeComponent
        UnusedFilesNotice { width: 860 }
    }
    Component {
        id: controllerComponent
        CleanupController {}
    }

    function listed(overrides) {
        const info = {state: "list", fileCount: 1250, bytesHuman: "96.0 MB", analysisCount: 1200, artworkCount: 40,
                      tempCount: 10, notes: [], consulted: ["export.pdb", "exportLibrary.db"], walkIncomplete: false,
                      refusal: ""};
        for (const key in overrides) {
            info[key] = overrides[key];
        }
        return info;
    }

    function make(info) {
        return createTemporaryObject(noticeComponent, testCase, {info: info});
    }

    // The count comes before the size, and the reason it matters follows.
    function test_countThenSize() {
        const notice = make(listed({}));
        verify(notice.visible);
        compare(notice.text, "This stick holds 1250 files, 96.0 MB, that no library on it uses: 1200 analysis files, "
                + "40 artwork images, 10 leftovers of saves that did not finish. Many small files make a backup of a "
                + "FAT32 stick slow.");
        verify(notice.text.indexOf("1250") < notice.text.indexOf("96.0 MB"), "the count first");
        verify(!/[–—]|--/.test(notice.text), "no dashes on screen");
    }

    function test_singulars() {
        const notice = make(listed({fileCount: 1, analysisCount: 1, artworkCount: 0, tempCount: 0, bytesHuman: "12 KB"}));
        compare(notice.text, "This stick holds 1 file, 12 KB, that no library on it uses: 1 analysis file. Many small "
                + "files make a backup of a FAT32 stick slow.");
    }

    function test_notesAndAnIncompleteWalkAreSaid() {
        const notice = make(listed({notes: ["The libraries on this stick name no artwork at all, so no artwork is listed."],
                                    walkIncomplete: true}));
        verify(notice.text.indexOf("name no artwork at all") > 0);
        verify(notice.text.indexOf("Part of the stick could not be read") > 0);
    }

    // A refused look shows the reason and no number at all.
    function test_aRefusalReplacesEveryNumber() {
        const notice = make(listed({state: "refused", refusal: "This stick has a onelibrary database that could not be read, "
                                    + "so which files it still needs is unknown. Nothing is offered."}));
        compare(notice.text, "This stick has a onelibrary database that could not be read, so which files it still needs "
                + "is unknown. Nothing is offered.");
        verify(!/\d{2,}/.test(notice.text), "no count on a refusal");
    }

    function test_nothingToSayIsSilent() {
        for (const state of ["idle", "nothing"]) {
            const notice = make(listed({state: state, fileCount: 0}));
            verify(!notice.visible, state);
        }
        const looking = make(listed({state: "scanning"}));
        verify(looking.visible);
        verify(looking.text.indexOf("Looking for files") === 0);
    }

    // The real controller on a stick copy: files nobody names are found
    // and counted, and a library that cannot be read makes it offer nothing.
    function test_aStickCopyIsLookedAt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.refreshUnusedFiles(stick + "/PIONEER");
        tryVerify(() => controller.unusedFiles.state === "list" || controller.unusedFiles.state === "nothing", 120000);
        const before = controller.unusedFiles.fileCount;
        compare(controller.unusedFiles.state, "list", "the fixture holds analysis files its rows do not name");

        verify(stickFixture.makeDirectory(stick + "/PIONEER/USBANLZ/P0ZZ/DEADBEEF"));
        for (const ext of ["DAT", "EXT", "2EX"]) {
            verify(stickFixture.writeText(stick + "/PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000." + ext, "analysis"));
        }
        controller.refreshUnusedFiles(stick + "/PIONEER");
        tryVerify(() => controller.unusedFiles.state === "list" && controller.unusedFiles.fileCount === before + 3, 120000,
                  "three more: " + controller.unusedFiles.fileCount + " of " + (before + 3));
        const notice = make(controller.unusedFiles);
        verify(notice.text.indexOf(String(before + 3)) >= 0, notice.text);

        // A OneLibrary that cannot be read: nothing offered, said why.
        verify(stickFixture.writeText(stick + "/PIONEER/rekordbox/exportLibrary.db", "this is not a database"));
        stickFixture.forgetCatalogs(stick);
        controller.refreshUnusedFiles(stick + "/PIONEER");
        tryVerify(() => controller.unusedFiles.state !== "scanning", 120000);
        compare(controller.unusedFiles.state, "refused");
        verify(controller.unusedFiles.refusal.length > 0);
        compare(make(controller.unusedFiles).text, controller.unusedFiles.refusal);
    }
}
