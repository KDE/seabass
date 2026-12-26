// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Create Libraries (#367): what its ticks ask for, what it says, and a real
// create onto an empty folder. The writing has its own tests
// (empty_libraries_test, libraries_creator_controller_test).
TestCase {
    id: testCase
    name: "LibrariesCreatorPage"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: pageComponent
        LibrariesCreatorPage {
            width: 880
            height: 660
            stickLabel: "BLANK"
        }
    }

    function makePage(mountPoint) {
        const page = createTemporaryObject(pageComponent, testCase, {
            mountPoint: mountPoint || "/nonexistent/BLANK",
            mediaController: {calls: [], detect: function() { this.calls.push("detect"); }},
        });
        verify(page !== null, "the page must instantiate");
        return page;
    }

    function test_allThreeAreTickedAndOneLibraryNeedsDeviceLibrary() {
        const page = makePage();
        const device = findChild(page, "deviceLibraryBox");
        const one = findChild(page, "oneLibraryBox");
        const engine = findChild(page, "engineBox");
        const button = findChild(page, "createButton");
        const schema = findChild(page, "schemaChoice");
        verify(device.checked && one.checked && engine.checked && button.enabled && schema.visible);
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/libraries-creator-page.png");
        }

        mouseClick(device);
        compare(one.checked, false, "no OneLibrary without DeviceLibrary");
        compare(one.enabled, false);
        compare(page.oneLibrary, false);
        mouseClick(device);
        verify(one.checked && one.enabled && page.oneLibrary, "and back with it");

        // Unticked by hand it stays off, also after DeviceLibrary went and came.
        mouseClick(one);
        compare(page.oneLibrary, false);
        mouseClick(device);
        mouseClick(device);
        verify(!one.checked && !page.oneLibrary && page.deviceLibrary);

        mouseClick(engine);
        compare(schema.visible, false, "no Engine, no version to choose");
        compare(button.enabled, true);
        mouseClick(device);
        compare(button.enabled, false, "nothing ticked, nothing to create");
    }

    function test_theQuestionNamesWhatIsCreated() {
        const page = makePage();
        const dialog = findChild(page, "confirmDialog");
        mouseClick(findChild(page, "createButton"));
        tryVerify(() => dialog.opened);
        compare(dialog.headline, "This creates on this stick, empty: DeviceLibrary, OneLibrary and "
                + FormatLabels.engineDjLibrary + ".");
        const back = (folders) => dialog.detailText.endsWith("There is no Undo: to go back, delete " + folders + ".");
        verify(back("PIONEER/rekordbox, PIONEER/USBANLZ (once there is one) and Engine Library"), dialog.detailText);
        verify(dialog.detailText.includes("no player has been tried"));
        dialog.close();
        page.engine = false;
        compare(dialog.headline, "This creates on this stick, empty: DeviceLibrary and OneLibrary.");
        page.deviceLibrary = false;
        page.engine = true;
        verify(back("Engine Library"), dialog.detailText);
        compare(dialog.headline, "This creates on this stick, empty: " + FormatLabels.engineDjLibrary + ".");
    }

    function test_aCreateReDetectsAndSaysSo() {
        const stick = stickFixture.scratchStick();
        verify(stick.length > 0);
        const page = makePage(stick);
        const dialog = findChild(page, "summaryDialog");
        page.create();
        tryVerify(() => dialog.opened, 60000, "the create must finish and open its summary");
        compare(page.controller.errorMessage, "");
        compare(findChild(dialog, "headlineLabel").text, "Libraries created.");
        compare(findChild(dialog, "countLabel").text, "3 libraries created.");
        compare(page.mediaController.calls.length, 1, "the stick list looks at the stick again");
        dialog.close();

        // Again: it has them now.
        page.create();
        tryVerify(() => dialog.opened, 60000);
        verify(page.controller.errorMessage.length > 0, "refused");
        verify(findChild(page, "errorLabel").visible);
        dialog.close();
    }

    function test_aCancelledCreateDoesNotReDetect() {
        const page = makePage();
        page.controller.writeFinished({written: 0, total: 3, unit: "libraries", verb: "created", cancelled: true,
                                       error: "", detail: "Stopped at your request. Nothing was created on the stick."});
        compare(page.mediaController.calls.length, 0);
    }
}
