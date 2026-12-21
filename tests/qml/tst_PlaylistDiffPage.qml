// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "WheelStep.js" as WheelStep

// PlaylistDiffPage.qml over the committed anonymized library, its real
// controller running: the pickers list the playlists, the page opens on
// the first one and its nearest relative, the diff rows render with
// their signs, a fold opens on click, the chips set B, and the page
// keeps one left line. With both catalogs, each side has its own catalog
// switch and lists that catalog's playlists. Saves a screenshot when
// SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "PlaylistDiffPage"
    width: 1200
    height: 760
    visible: true
    when: windowShown

    AppSettingsController { id: realAppSettings }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // Pastes the clipboard, to read what a copy put there: a TextEdit,
    // so the lines stay lines.
    TextEdit {
        id: clipboardSink
        visible: false
        textFormat: TextEdit.PlainText
    }

    Component {
        id: pageComponent
        PlaylistDiffPage {
            width: 1180
            height: 740
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
            appSettingsController: realAppSettings
        }
    }

    function openOnAFreshCopy(withRekordbox) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            enginePath: stick + "/Engine Library",
            rekordboxPath: withRekordbox ? stick + "/PIONEER" : "",
        });
        verify(page !== null, "the page must instantiate");
        tryCompare(page.controller, "busy", false, 60000);
        compare(page.controller.errorMessage, "");
        waitForRendering(page);
        return page;
    }

    function rowsOf(page) {
        return findChild(page, "diffList");
    }

    function test_opensOnTheFirstPlaylistAndItsNearestRelative() {
        const page = openOnAFreshCopy();
        const controller = page.controller;
        compare(controller.playlistNamesA.length, 30, "the three empty playlists have no track to name them");
        verify(!findChild(page, "sourceToggleA").visible, "one catalog, no switch");
        compare(controller.playlistA, "Playlist 000");
        compare(controller.playlistB, "Playlist 019");
        const comboA = findChild(page, "playlistACombo");
        const comboB = findChild(page, "playlistBCombo");
        compare(comboA.count, 30);
        compare(comboA.currentText, "Playlist 000");
        compare(comboB.currentText, "Playlist 019");
        compare(findChild(page, "onlyACount").text, "−0");
        compare(findChild(page, "onlyBCount").text, "+10");
        compare(findChild(page, "sharedCount").text, "100");
        compare(findChild(page, "verdict").text, "Playlist 019 is Playlist 000 plus 10 tracks.");
    }

    // A row shades, and so does its partner, with the pointer over its
    // text: under org.kde.desktop a Label has a HoverHandler of its own,
    // and the MouseArea's hover under it never fired.
    function test_aRowShadesUnderItsText() {
        const page = openOnAFreshCopy();
        const list = rowsOf(page);
        const added = list.itemAtIndex(3);
        compare(added.kind, "onlyB");
        let title = null;
        const walk = item => {
            if (title === null && item.visible && item.text === added.rightTitle && item.width > 0) {
                title = item;
            }
            for (let i = 0; i < item.children.length && title === null; ++i) {
                walk(item.children[i]);
            }
        };
        walk(added);
        verify(title !== null, "the title of " + added.rightTitle);
        mouseMove(page, 2, 2);
        tryVerify(() => !added.hovered, 1000, "not hovered to begin with");
        mouseMove(title, 4, title.height / 2);
        tryVerify(() => added.hovered && Qt.colorEqual(added.color, Theme.rowHover), 1000,
                  "shaded under the title: " + added.color);
        mouseMove(page, 2, 2);
        tryVerify(() => !added.hovered, 1000, "not once the pointer has gone");
    }

    // The hundred identical rows fold to their last two plus one fold
    // row; the ten added rows follow, green, with a plus.
    function test_identicalRunsFoldAndOpenOnClick() {
        const page = openOnAFreshCopy();
        const list = rowsOf(page);
        compare(list.count, 13);
        const fold = list.itemAtIndex(0);
        verify(fold !== null, "the fold row is up");
        compare(fold.kind, "fold");
        compare(fold.foldCount, 98);
        const added = list.itemAtIndex(3);
        compare(added.kind, "onlyB");
        compare(added.rightPosition, 101);
        compare(added.leftKind, "");
        mouseClick(fold);
        tryCompare(list, "count", 110);
        compare(list.itemAtIndex(0).kind, "same");
        compare(list.itemAtIndex(0).leftPosition, 1);
    }

    function test_theFoldCheckBoxFoldsAndUnfolds() {
        const page = openOnAFreshCopy();
        const check = findChild(page, "foldCheck");
        compare(check.checked, true);
        mouseClick(check);
        compare(page.controller.foldIdentical, false);
        tryCompare(rowsOf(page), "count", 110);
        mouseClick(check);
        tryCompare(rowsOf(page), "count", 13);
    }

    function test_swapTurnsThePlusIntoAMinus() {
        const page = openOnAFreshCopy();
        mouseClick(findChild(page, "swapButton"));
        compare(page.controller.playlistA, "Playlist 019");
        compare(findChild(page, "onlyACount").text, "−10");
        compare(findChild(page, "onlyBCount").text, "+0");
        compare(rowsOf(page).itemAtIndex(3).kind, "onlyA");
    }

    // The chips under the pickers: A's relatives, most alike first, and
    // a click sets B. Playlist 004 is the first thirty of Playlist 000.
    function test_aRelativeChipSetsB() {
        const page = openOnAFreshCopy();
        const chips = [];
        function collect(item) {
            if (item.objectName === "relativeChip") {
                chips.push(item);
            }
            for (let i = 0; i < item.children.length; ++i) {
                collect(item.children[i]);
            }
        }
        collect(findChild(page, "relatives"));
        verify(chips.length >= 2, "A has relatives: " + chips.length);
        compare(chips[0].modelData.name, "Playlist 019");
        compare(chips[0].modelData.relation, "superset");
        compare(chips[1].modelData.name, "Playlist 004");
        compare(chips[1].modelData.relation, "subset");
        mouseClick(chips[1]);
        compare(page.controller.playlistB, "Playlist 004");
        compare(findChild(page, "verdict").text, "Playlist 004 is Playlist 000 minus 70 tracks.");
    }

    // A reordered pair: moved rows on both sides, amber, each naming the
    // other's position, and the ribbons canvas over the list.
    function test_movedTracksShowOnBothSides() {
        const page = openOnAFreshCopy();
        page.controller.playlistA = "Playlist 003";
        page.controller.playlistB = "Playlist 025";
        page.controller.foldIdentical = false;
        const list = rowsOf(page);
        tryVerify(() => list.count > 90);
        compare(page.controller.movedCount, 36);
        let movedLeft = 0;
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Visible);
            const row = list.itemAtIndex(i);
            if (row && row.leftKind === "moved") {
                ++movedLeft;
                verify(row.leftPartnerPosition > 0, "a moved row names where the track went");
            }
        }
        compare(movedLeft, 36);
        const ribbons = findChild(page, "ribbons");
        verify(ribbons !== null);
        compare(ribbons.width, list.width);
    }

    // One left line: the breadcrumb, the A picker's label and the list
    // all start at Theme.pageMargin.
    function test_oneLeftLine() {
        const page = openOnAFreshCopy();
        const labelA = findChild(page, "labelA");
        const list = rowsOf(page);
        const header = findChild(page, "columnHeader");
        compare(Math.round(labelA.mapToItem(page, 0, 0).x), Theme.pageMargin);
        compare(Math.round(list.mapToItem(page, 0, 0).x), Theme.pageMargin);
        compare(Math.round(header.mapToItem(page, 0, 0).x), Theme.pageMargin);
    }

    // Switching source rescans: nothing of the catalog shown so far stays
    // on the page, neither while the scan runs nor once it has failed.
    function test_aFailedRescanLeavesNothingBehind() {
        const page = openOnAFreshCopy();
        verify(rowsOf(page).count > 0);
        compare(findChild(page, "headerA").title, "Playlist 000");
        page.controller.scan("", testCase.fixtureRoot + "/no-such-stick/Engine Library");
        compare(rowsOf(page).count, 0);
        compare(findChild(page, "headerA").title, "");
        compare(findChild(page, "headerB").title, "");
        compare(findChild(page, "playlistACombo").count, 0);
        tryCompare(page.controller, "busy", false, 60000);
        verify(page.controller.errorMessage.length > 0);
        compare(rowsOf(page).count, 0);
        compare(findChild(page, "headerA").title, "");
        compare(findChild(page, "playlistACombo").count, 0);
    }

    // Both catalogs: a switch beside each picker, each picker listing its
    // own catalog's playlists. Engine on both sides to begin with, as the
    // page always opened; B to DeviceLibrary changes B's list alone.
    function test_eachSideHasItsOwnCatalog() {
        const page = openOnAFreshCopy(true);
        const controller = page.controller;
        const toggleA = findChild(page, "sourceToggleA");
        const toggleB = findChild(page, "sourceToggleB");
        verify(toggleA !== null && toggleB !== null);
        verify(toggleA.visible && toggleB.visible);
        waitForRendering(page);
        // The page gives them no width: they have their own.
        verify(toggleA.width >= Theme.compactComboWidth, "A is " + toggleA.width + " wide");
        verify(toggleB.width >= Theme.compactComboWidth, "B is " + toggleB.width + " wide");
        compare(findChild(page, "librarySourceToggle"), null, "no third switch in the header");
        compare(toggleA.current, "engine");
        compare(toggleB.current, "engine");
        verify(toggleA.hasOneLibrary, "the fixture has a OneLibrary catalog");
        const comboA = findChild(page, "playlistACombo");
        const comboB = findChild(page, "playlistBCombo");
        compare(comboA.count, 30);
        compare(comboB.count, 30);
        compare(findChild(page, "headerACatalog").visible, false);

        toggleB.sourceRequested("rekordbox");
        compare(controller.formatB, "rekordbox");
        compare(toggleB.current, "rekordbox");
        compare(toggleA.current, "engine");
        compare(comboA.count, 30, "A's list is still Engine's");
        compare(comboB.count, controller.playlistNamesB.length);
        verify(comboB.count !== 30, "B lists DeviceLibrary's playlists: " + comboB.count);
        verify(controller.playlistNamesB.indexOf(comboB.currentText) >= 0);
        compare(findChild(page, "headerACatalog").text, "Engine DJ");
        compare(findChild(page, "headerBCatalog").text, "DeviceLibrary");
        verify(findChild(page, "headerBCatalog").visible);

        // Swap takes the catalogs along.
        mouseClick(findChild(page, "swapButton"));
        compare(toggleA.current, "rekordbox");
        compare(toggleB.current, "engine");
        compare(comboB.count, 30);
    }

    // #361: a "<name> tracks" playlist paired with Engine's "<name>" is
    // compared as that playlist, as Library Health does: B's picker for
    // DeviceLibrary or OneLibrary lists Holder, never the child. An
    // unreadable pairing file is said on the page, and those catalogs
    // are left out rather than shown unfolded.
    function test_aPairedTracksChildIsComparedAsItsEnginePlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantFolder(stick, "Holder", "rekordbox"), "rekordbox's Holder");
        verify(stickFixture.plantFolder(stick, "Holder", "onelibrary"), "OneLibrary's Holder");
        verify(stickFixture.plantFolder(stick, "Holder", "engine"), "Engine's Holder, holding a playlist");
        compare(stickFixture.plantPlaylist(stick, "Holder/Holder tracks", ["rekordbox", "onelibrary"], 2,
                                                 ["Holder", "Holder tracks"]).length, 2,
                "the child in rekordbox and OneLibrary");
        const open = () => {
            const page = createTemporaryObject(pageComponent, testCase,
                                               {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
            verify(page !== null, "the page must instantiate");
            tryCompare(page.controller, "busy", false, 60000);
            return page;
        };
        const listed = (page, format) => {
            findChild(page, "sourceToggleB").sourceRequested(format);
            compare(page.controller.formatB, format);
            compare(findChild(page, "playlistBCombo").count, page.controller.playlistNamesB.length,
                    "B's picker lists the catalog's playlists");
            return page.controller.playlistNamesB;
        };

        let page = open();
        compare(page.controller.errorMessage, "");
        verify(listed(page, "rekordbox").indexOf("Holder/Holder tracks") >= 0, "unpaired: a playlist of its own");

        verify(stickFixture.pairTracksChild(stick, "Holder"), "paired");
        page = open();
        compare(page.controller.errorMessage, "");
        for (const format of ["rekordbox", "onelibrary"]) {
            const names = listed(page, format);
            verify(names.indexOf("Holder/Holder tracks") < 0, format + ", paired: never under its own name");
            verify(names.indexOf("Holder") >= 0, format + ": compared as Engine's Holder");
            compare(page.controller.playlistTrackCountsB["Holder"], 2, format + ": the child's tracks are Holder's");
        }

        verify(stickFixture.writeText(stick + "/Seabass/playlist-tracks-children.tsv", "not this format\n"));
        page = open();
        verify(page.controller.errorMessage.indexOf("cannot read its list of the playlists that hold an Engine "
                                                    + "playlist's own tracks") >= 0,
               "an unreadable pairing file is said: " + page.controller.errorMessage);
        compare(page.controller.formats, ["engine"], "the Pioneer catalogs left out, not shown unfolded");
    }

    // A chip for another catalog's playlist names that catalog and sets
    // B's catalog with B. Engine's Playlist 010 and DeviceLibrary's
    // Playlist 000 share 46 files (see playlist_diff_controller_test).
    function test_aChipForAnotherCatalogSetsItsCatalog() {
        const page = openOnAFreshCopy(true);
        page.controller.playlistA = "Playlist 010";
        // The chips' Flow places them on the next polish.
        waitForRendering(page);
        const chips = [];
        function collect(item) {
            if (item.objectName === "relativeChip") {
                chips.push(item);
            }
            for (let i = 0; i < item.children.length; ++i) {
                collect(item.children[i]);
            }
        }
        tryVerify(() => { chips.length = 0; collect(findChild(page, "relatives")); return chips.length > 0; });
        let chip = null;
        for (let i = 0; i < chips.length; ++i) {
            if (chips[i].modelData.label === "DeviceLibrary: Playlist 000") {
                chip = chips[i];
            }
        }
        verify(chip !== null, "a chip names DeviceLibrary's Playlist 000");
        mouseClick(chip);
        compare(page.controller.formatB, "rekordbox");
        compare(page.controller.playlistB, "Playlist 000");
        compare(findChild(page, "sharedCount").text, "46");
        compare(findChild(page, "onlyACount").text, "−4");
        compare(findChild(page, "onlyBCount").text, "+3");
        verify(chip.highlighted, "the chip for B is lit");
    }

    // One left line with the switches in the row: A's label still starts it.
    function test_oneLeftLineWithTwoCatalogs() {
        const page = openOnAFreshCopy(true);
        compare(Math.round(findChild(page, "labelA").mapToItem(page, 0, 0).x), Theme.pageMargin);
        compare(Math.round(rowsOf(page).mapToItem(page, 0, 0).x), Theme.pageMargin);
        compare(Math.round(findChild(page, "columnHeader").mapToItem(page, 0, 0).x), Theme.pageMargin);
        const toggleA = findChild(page, "sourceToggleA");
        const comboA = findChild(page, "playlistACombo");
        verify(toggleA.mapToItem(page, 0, 0).x > findChild(page, "labelA").mapToItem(page, 0, 0).x);
        verify(comboA.mapToItem(page, 0, 0).x > toggleA.mapToItem(page, 0, 0).x);
        verify(comboA.width > 100, "the picker keeps room: " + comboA.width);
    }

    // #406: scrolling the differences folds the pickers, the chips and
    // the summary away and leaves the crumb, the column header naming A
    // and B, and the list; back at the top of the list they come back
    // (ScrollCollapse, as Clean Up Duplicates does).
    function test_scrollingFoldsThePickersAndTheSummary() {
        const page = openOnAFreshCopy();
        page.controller.foldIdentical = false;
        const list = rowsOf(page);
        tryCompare(list, "count", 110);
        // What folds, read through controls the page always had: an
        // item reports itself hidden when a parent of it is.
        const comboA = findChild(page, "playlistACombo");
        const summaryRow = findChild(page, "summaryRow");
        verify(comboA.visible && summaryRow.visible, "both show before any scroll");
        const columnHeader = findChild(page, "columnHeader");
        waitForPolish(page);
        const fullHeader = page.header.height;
        const listTop = list.mapToItem(page, 0, 0).y;
        for (let i = 0; i < 10 && (comboA.visible || summaryRow.visible); ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        tryVerify(() => !comboA.visible && !summaryRow.visible, 2000, "scrolling never folded the header");
        waitForPolish(page);
        verify(page.header.height < fullHeader - 20, "folded " + page.header.height + ", was " + fullHeader);
        tryVerify(() => list.mapToItem(page, 0, 0).y < listTop - 40, 2000,
                  "the list took the room: " + list.mapToItem(page, 0, 0).y + ", was " + listTop);
        verify(columnHeader.visible, "the column header naming A and B stays");
        compare(findChild(page, "headerA").title, "Playlist 000");
        verify(findChild(page.header, "crumbRow").visible, "the crumb stays");
        compare(Math.round(list.mapToItem(page, 0, 0).x), Theme.pageMargin, "one left line folded too");
        compare(Math.round(columnHeader.mapToItem(page, 0, 0).x), Theme.pageMargin);
        if (screenshotDir && screenshotDir.length > 0) {
            wait(300);
            grabImage(page).save(screenshotDir + "/playlist-diff-page-folded.png");
        }
        list.positionViewAtBeginning();
        tryCompare(page.header, "height", fullHeader, 2000, "the header did not unfold at the top");
        tryVerify(() => comboA.visible && summaryRow.visible, 2000, "the pickers and the summary are back");
        // The body's own layout settles a polish after the header's.
        tryVerify(() => Math.abs(list.mapToItem(page, 0, 0).y - listTop) < 0.5, 2000,
                  "the list is back where it was: " + list.mapToItem(page, 0, 0).y + ", was " + listTop);
        if (screenshotDir && screenshotDir.length > 0) {
            wait(300);
            grabImage(page).save(screenshotDir + "/playlist-diff-page-unfolded.png");
        }
    }

    // The fold never takes keyboard focus with it: a picker that has it
    // when the header folds hands it to the list.
    function test_foldingKeepsKeyboardFocusOnThePage() {
        const page = openOnAFreshCopy();
        page.controller.foldIdentical = false;
        const list = rowsOf(page);
        tryCompare(list, "count", 110);
        const comboA = findChild(page, "playlistACombo");
        comboA.forceActiveFocus();
        verify(comboA.activeFocus);
        for (let i = 0; i < 10 && comboA.visible; ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        tryVerify(() => !comboA.visible, 2000, "scrolling never folded the header");
        verify(list.activeFocus, "the list has the focus the folded picker had");
    }

    // The copy actions stay with the page folded: they sit in the column
    // header, which never folds, and copy the same text the controller
    // gives for each side.
    function test_copyActionsStayWhenFolded() {
        const page = openOnAFreshCopy();
        page.controller.foldIdentical = false;
        const list = rowsOf(page);
        tryCompare(list, "count", 110);
        const comboA = findChild(page, "playlistACombo");
        for (let i = 0; i < 10 && comboA.visible; ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        tryVerify(() => !comboA.visible, 2000, "scrolling never folded the header");
        waitForPolish(page);
        const copyA = findChild(page, "copyOnlyA");
        const copyB = findChild(page, "copyOnlyB");
        verify(copyA.visible && copyB.visible, "both copy actions show folded");
        const columnHeader = findChild(page, "columnHeader");
        for (const button of [copyA, copyB]) {
            const top = button.mapToItem(columnHeader, 0, 0);
            verify(top.y >= -0.5 && top.y + button.height <= columnHeader.height + 0.5
                   && top.x >= 0 && top.x + button.width <= columnHeader.width + 0.5,
                   button.objectName + " sits in the column header");
        }
        verify(!copyA.enabled, "nothing is only in A");
        verify(copyB.enabled, "ten tracks are only in B");
        const expected = page.controller.onlyInBText();
        verify(expected.length > 0);
        clipboardSink.text = "";
        mouseClick(copyB);
        clipboardSink.paste();
        compare(clipboardSink.text, expected, "the tracks only in B are on the clipboard");
    }

    function test_screenshot() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        const page = openOnAFreshCopy();
        grabImage(page).save(screenshotDir + "/playlist-diff-page.png");
        page.controller.playlistA = "Playlist 003";
        page.controller.playlistB = "Playlist 025";
        waitForRendering(page);
        grabImage(page).save(screenshotDir + "/playlist-diff-page-moved.png");
        const both = openOnAFreshCopy(true);
        both.controller.playlistA = "Playlist 010";
        both.controller.chooseB("rekordbox", "Playlist 000");
        waitForRendering(both);
        grabImage(both).save(screenshotDir + "/playlist-diff-page-catalogs.png");
    }
}
