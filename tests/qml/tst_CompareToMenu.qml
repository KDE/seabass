// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// "Compare to..." in Browse's playlist menu (#396), on the real page,
// opened by a right click on a sidebar row: the submenu is the stick's
// tree with each folder a submenu, without the playlist the menu is for
// or an empty folder (over a held library). On a copy of a stick, with
// Compare Playlists pushed the way Main.qml pushes it and its real
// controller reading the same library, a playlist picked two folders
// down, or one whose title holds a "/", opens Compare Playlists on both,
// compared.
//
// The held library: six tracks, "Held Track 1000" to "1005" (index 0 to 5), and a tree:
//   Sets                 (folder)
//     Sets/Peak          tracks 4, 3, 2
//     Sets/Warm Up       tracks 0, 1, 2
//     Sets/Deep          (folder)
//       Sets/Deep/Late   tracks 4, 5
//   Nothing              (folder, empty)
//   Sets/Solo            tracks 0, 1: a title of its own, at the top
//   Held Playlist        all six, outside every folder
TestCase {
    id: testCase
    name: "CompareToMenu"
    width: 1100
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    readonly property var treeNodes: [
        {path: "Sets", ownName: "Sets", depth: 0, folder: true},
        {path: "Sets/Peak", ownName: "Peak", depth: 1, folder: false},
        {path: "Sets/Warm Up", ownName: "Warm Up", depth: 1, folder: false},
        {path: "Sets/Deep", ownName: "Deep", depth: 1, folder: true},
        {path: "Sets/Deep/Late", ownName: "Late", depth: 2, folder: false},
        {path: "Nothing", ownName: "Nothing", depth: 0, folder: true},
        {path: "Sets/Solo", ownName: "Sets/Solo", depth: 0, folder: false}]
    readonly property string extra: "Sets/Peak@4-2|Sets/Warm Up@0-2|Sets/Deep/Late@4-5|Sets/Solo@0-1"

    // Browse in a StackView, and Compare Playlists pushed over it as
    // Main.qml does on playlistCompareRequested.
    Component {
        id: stackComponent
        StackView {
            id: stack
            property var pageProperties: ({})
            Component {
                id: diffComponent
                PlaylistDiffPage {
                    appSettingsController: realAppSettings
                }
            }
            Component {
                id: browseComponent
                ScanPage {
                    id: browse
                    onPlaylistCompareRequested: (format, playlistA, playlistB) => stack.push(diffComponent, {
                        stickLabel: browse.stickLabel,
                        rekordboxPath: browse.rekordboxPath,
                        enginePath: browse.enginePath,
                        initialFormat: format,
                        initialPlaylistA: playlistA,
                        initialPlaylistB: playlistB,
                    })
                }
            }
            Component.onCompleted: push(browseComponent, pageProperties, StackView.Immediate)
        }
    }

    // An Engine stick: Compare Playlists then reads the held library too
    // (its rekordbox side would look for an export.pdb the scratch folder
    // does not have).
    function makeStack(nodes, extraPlaylists) {
        realAppSettings.experimentalFeaturesEnabled = false;
        const root = stickFixture.scratchDirectory();
        verify(root.length > 0);
        browseFixture.holdCues(6, false, true, "", extraPlaylists);
        browseFixture.setPlaylistNodes(nodes);
        browseFixture.releaseCues();
        const stack = createTemporaryObject(stackComponent, testCase, {
            width: 1100, height: 680, pageProperties: {
                stickLabel: "TESTSTICK", rekordboxPath: "", enginePath: root + "/Engine Library",
                playbackController: realPlayback, appSettingsController: realAppSettings, keepController: null}});
        verify(stack !== null);
        const page = stack.currentItem;
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.indexOf("Held Playlist") >= 0 && !scan.busy && !scan.cuesPending, 10000);
        waitForRendering(page);
        return stack;
    }

    function cleanup() {
        browseFixture.releaseCues();
        browseFixture.restore();
    }

    function sidebarRow(page, label) {
        const list = findChild(page, "playlistList");
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            const item = list.itemAtIndex(i);
            if (item && item.label === label) {
                return item;
            }
        }
        return null;
    }

    // The playlist's menu, by a right click on its row in the sidebar.
    function rightClickRow(page, label) {
        const row = sidebarRow(page, label);
        verify(row !== null, label + " is in the sidebar");
        waitForRendering(row);
        mouseClick(row, row.width * 0.5, row.height / 2, Qt.RightButton);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        verify(waitForPolish(menu.contentItem));
        return menu;
    }

    // The item a menu shows for its submenu.
    function itemOf(menu, submenu) {
        for (let i = 0; i < menu.count; ++i) {
            if (menu.menuAt(i) === submenu) {
                return menu.itemAt(i);
            }
        }
        return null;
    }

    // Whether a menu entry is shown: by its height, as a closed submenu's
    // entries are never visible (the page hides one with a height of 0).
    function shown(item) {
        return item.height > 0;
    }

    // What a menu shows, as text: its entries in order, a submenu as its
    // title with its own entries in brackets, a greyed out entry with a
    // "~" in front.
    function shape(menu) {
        const out = [];
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (!shown(item)) {
                continue;
            }
            const sub = menu.menuAt(i);
            const mark = item.enabled ? "" : "~";
            out.push(sub !== null ? mark + sub.title + "[" + shape(sub) + "]" : mark + item.text);
        }
        return out.join(", ");
    }

    // The visible entries of the playlist menu, by objectName, up to the
    // first separator.
    function topEntries(menu) {
        const names = [];
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (item.visible) {
                names.push(menu.menuAt(i) !== null ? menu.menuAt(i).objectName : item.objectName);
            }
        }
        return names;
    }

    // Scrolls a long menu to one of its entries: one out of view is not
    // where a click would land.
    function reveal(menu, item) {
        for (let i = 0; i < menu.count; ++i) {
            if (menu.itemAt(i) === item) {
                menu.contentItem.positionViewAtIndex(i, ListView.Contain);
                break;
            }
        }
        waitForPolish(menu.contentItem);
        verify(item.visible, item.text + " is in view");
    }

    function click(menu, item) {
        reveal(menu, item);
        mouseClick(item);
    }

    // Opens a submenu by its entry, as the pointer resting on it does,
    // and it stays open.
    function openSubmenu(parentMenu, submenu) {
        const item = itemOf(parentMenu, submenu);
        verify(item !== null && shown(item) && item.enabled, submenu.title + " is offered");
        if (Qt.styleHints.useHoverEffects) {
            reveal(parentMenu, item);
            mouseMove(item, item.width / 2, item.height / 2);
        } else {
            // No hover is delivered here (macOS offscreen sets useHoverEffects off, and a control's hover
            // is off with it): the entry is opened by the click a hand makes, which opens it everywhere
            // (test_aClickOpensTheSubmenusWithoutAHover). Where hover is delivered, the pointer's rest
            // opens it, as above.
            handClick(parentMenu, item);
        }
        tryCompare(submenu, "opened", true, 5000, submenu.title + " opens");
        wait(500);
        verify(submenu.opened, submenu.title + " stays open");
        waitForPolish(submenu.contentItem);
    }

    // A click as a hand makes one, with no rest on the entry first: the
    // pointer comes, presses, and lets go 80 ms later. Not mouseClick: its
    // press and release in the same instant leave the xcb window a hover
    // of its own a moment later, at a point the test never moved to, that
    // makes another entry current and closes a submenu just opened; Add
    // To's closes the same way (offscreen, neither does).
    function handClick(menu, item) {
        reveal(menu, item);
        mouseMove(item, item.width / 2, item.height / 2);
        mousePress(item, item.width / 2, item.height / 2);
        wait(80);
        mouseRelease(item, item.width / 2, item.height / 2);
    }

    // Opens a submenu by a click on its entry, straight away, and it
    // stays open.
    function clickSubmenu(parentMenu, submenu) {
        const item = itemOf(parentMenu, submenu);
        verify(item !== null && shown(item) && item.enabled, submenu.title + " is offered");
        handClick(parentMenu, item);
        tryCompare(submenu, "opened", true, 2000, submenu.title + " opens on the click");
        wait(500);
        verify(submenu.opened, submenu.title + " stays open");
        verify(parentMenu.opened, "and so does the menu it is in");
    }

    function entryNamed(menu, text) {
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (shown(item) && menu.menuAt(i) === null && item.text === text) {
                return item;
            }
        }
        return null;
    }

    function submenuTitled(menu, title) {
        for (let i = 0; i < menu.count; ++i) {
            const sub = menu.menuAt(i);
            if (sub !== null && shown(menu.itemAt(i)) && sub.title === title) {
                return sub;
            }
        }
        return null;
    }

    // A top-level playlist: "Compare to..." under the pop-up, and its
    // submenu the tree without the playlist, folders as submenus that
    // open, the empty folder left out and a title with a "/" one entry.
    function test_theSubmenuIsTheStickTree() {
        const stack = makeStack(treeNodes, extra);
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Held Playlist");
        const compareMenu = findChild(page, "compareToMenu");
        verify(compareMenu !== null);
        compare(compareMenu.title, "Compare to...");
        // In its place: under the pop-up, before the separator and the
        // rest, which keep their order.
        const top = topEntries(menu);
        compare(top.indexOf("compareToMenu"), top.indexOf("openPlaylistPopupItem") + 1, top.join(", "));
        verify(top.indexOf("playlistPopupSeparator") > top.indexOf("compareToMenu"), top.join(", "));
        compare(shape(compareMenu), "Sets[Peak, Warm Up, Deep[Late]], Sets/Solo");
        openSubmenu(menu, compareMenu);
        const sets = submenuTitled(compareMenu, "Sets");
        verify(sets !== null, "Sets is a submenu");
        openSubmenu(compareMenu, sets);
        const deep = submenuTitled(sets, "Deep");
        verify(deep !== null, "Sets/Deep is a submenu of Sets");
        openSubmenu(sets, deep);
        verify(entryNamed(deep, "Late") !== null, "Late is in Deep");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // A playlist inside a folder is left out of its own folder.
    function test_aPlaylistInAFolderIsLeftOutOfIt() {
        const stack = makeStack(treeNodes, extra);
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Peak");
        compare(shape(findChild(page, "compareToMenu")), "Sets[Warm Up, Deep[Late]], Sets/Solo, Held Playlist");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // ---- Picked: Compare Playlists on a copy of a stick ----

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_PlaylistDiffPage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // The fixture's Engine library, its thirty playlists with tracks at
    // the top, and two planted with a track of their own each: "Late"
    // two folders down (Crates/Deep/Late) and "AC/DC", a title with a
    // "/", at the top. Browse and Compare Playlists both read it.
    function makeStickStack() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Crates", "Deep", "Late"], "late.mp3").length > 0);
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["AC/DC"], "acdc.mp3").length > 0);
        const stack = createTemporaryObject(stackComponent, testCase, {
            width: 1100, height: 680, pageProperties: {
                stickLabel: "TESTSTICK", rekordboxPath: "", enginePath: stick + "/Engine Library",
                playbackController: realPlayback, appSettingsController: realAppSettings, keepController: null}});
        verify(stack !== null);
        const page = stack.currentItem;
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.indexOf("Crates/Deep/Late") >= 0 && !scan.busy, 60000, "the stick is read");
        waitForRendering(page);
        return stack;
    }

    function diffPageOf(stack) {
        tryCompare(stack, "depth", 2);
        tryCompare(stack, "busy", false);
        const diff = stack.currentItem;
        verify(diff instanceof PlaylistDiffPage, "Compare Playlists is on top");
        tryCompare(diff.controller, "busy", false, 60000);
        compare(diff.controller.errorMessage, "");
        waitForRendering(diff);
        return diff;
    }

    // A playlist picked two folders down, by the pointer through the
    // submenus: Compare Playlists opens on both, compared.
    function test_aPlaylistInAFolderIsCompared() {
        const stack = makeStickStack();
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Playlist 000");
        const compareMenu = findChild(page, "compareToMenu");
        const shown = shape(compareMenu);
        verify(shown.indexOf("Playlist 000") < 0, shown);
        verify(shown.indexOf("Deep[") > 0 && shown.indexOf("AC/DC") >= 0, shown);
        openSubmenu(menu, compareMenu);
        const crates = submenuTitled(compareMenu, "Crates");
        verify(crates !== null, "Crates is a submenu: " + shown);
        openSubmenu(compareMenu, crates);
        const deep = submenuTitled(crates, "Deep");
        verify(deep !== null, "Deep is a submenu of Crates: " + shown);
        openSubmenu(crates, deep);
        const late = entryNamed(deep, "Late");
        verify(late !== null, "Late is in Deep");
        click(deep, late);
        tryCompare(menu, "visible", false);

        const diff = diffPageOf(stack);
        compare(diff.controller.formatA, "engine");
        compare(diff.controller.formatB, "engine");
        compare(diff.controller.playlistA, "Playlist 000");
        compare(diff.controller.playlistB, "Crates/Deep/Late");
        compare(findChild(diff, "playlistACombo").currentText, "Playlist 000");
        compare(findChild(diff, "playlistBCombo").currentText, "Crates/Deep/Late");
        compare(findChild(diff, "onlyACount").text, "−100");
        compare(findChild(diff, "onlyBCount").text, "+1");
        compare(findChild(diff, "sharedCount").text, "0");
        verify(findChild(diff, "diffList").count > 0, "the rows are shown");
    }

    // Clicked through without resting on an entry first: "Compare to..."
    // and each folder open on the click and stay open, and the playlist
    // clicked is compared.
    function test_aClickOpensTheSubmenusWithoutAHover() {
        const stack = makeStickStack();
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Playlist 000");
        const compareMenu = findChild(page, "compareToMenu");
        clickSubmenu(menu, compareMenu);
        const crates = submenuTitled(compareMenu, "Crates");
        verify(crates !== null, "Crates is a submenu");
        clickSubmenu(compareMenu, crates);
        const deep = submenuTitled(crates, "Deep");
        verify(deep !== null, "Deep is a submenu of Crates");
        clickSubmenu(crates, deep);
        verify(compareMenu.opened && menu.opened, "the menus above stay open");
        const late = entryNamed(deep, "Late");
        verify(late !== null, "Late is in Deep");
        handClick(deep, late);
        tryCompare(menu, "visible", false);
        const diff = diffPageOf(stack);
        compare(diff.controller.playlistA, "Playlist 000");
        compare(diff.controller.playlistB, "Crates/Deep/Late");
        compare(findChild(diff, "onlyBCount").text, "+1");
    }

    // With renames staged and not saved (the folder holding the playlist
    // the menu is for, and the playlist picked), Compare Playlists gets
    // the names the stick still has for both: the stick is what it reads.
    function test_stagedRenamesAreComparedByTheSticksNames() {
        const stack = makeStickStack();
        const page = stack.currentItem;
        const engine = page.enginePath;
        const edits = page.playlistEditController;
        const scan = findChild(page, "scanController");
        const count001 = scan.playlistTrackCounts["Playlist 001"];
        verify(count001 > 0, "Playlist 001 has tracks");
        edits.discardLeftOverEdits("", engine);
        verify(edits.renamePlaylist("", engine, "Crates", "Bins", ["Crates"]), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        verify(edits.renamePlaylist("", engine, "Playlist 001", "Renamed 001", ["Playlist 001"]), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        tryVerify(() => scan.playlistNames.indexOf("Bins/Deep/Late") >= 0
                  && scan.playlistNames.indexOf("Renamed 001") >= 0, 10000, "the list shows the new names");

        const menu = rightClickRow(page, "Late");
        const compareMenu = findChild(page, "compareToMenu");
        verify(shape(compareMenu).indexOf("Bins[Deep[") < 0, "Late's own folders hold nothing else: " + shape(compareMenu));
        openSubmenu(menu, compareMenu);
        const renamed = entryNamed(compareMenu, "Renamed 001");
        verify(renamed !== null, "Renamed 001 is offered under its new name: " + shape(compareMenu));
        click(compareMenu, renamed);

        const diff = diffPageOf(stack);
        compare(diff.controller.playlistA, "Crates/Deep/Late", "A by the stick's name, not Bins/Deep/Late");
        compare(diff.controller.playlistB, "Playlist 001", "B by the stick's name, not Renamed 001");
        compare(findChild(diff, "onlyACount").text, "−1");
        compare(findChild(diff, "onlyBCount").text, "+" + count001);
        compare(findChild(diff, "sharedCount").text, "0");
        edits.discardLeftOverEdits("", engine);
        EditSessionRegistry.discardAll();
    }

    // From a playlist inside a folder, a title holding a "/" picked at
    // the top: compared as the one playlist it is.
    function test_aTitleWithASlashIsCompared() {
        const stack = makeStickStack();
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Late");
        const compareMenu = findChild(page, "compareToMenu");
        verify(shape(compareMenu).indexOf("Late") < 0, shape(compareMenu));
        openSubmenu(menu, compareMenu);
        const acdc = entryNamed(compareMenu, "AC/DC");
        verify(acdc !== null, "AC/DC is one entry at the top");
        click(compareMenu, acdc);

        const diff = diffPageOf(stack);
        compare(diff.controller.playlistA, "Crates/Deep/Late");
        compare(diff.controller.playlistB, "AC/DC");
        compare(findChild(diff, "onlyACount").text, "−1");
        compare(findChild(diff, "onlyBCount").text, "+1");
        compare(findChild(diff, "sharedCount").text, "0");
    }

    // The menu opened again on another playlist shows that one's tree:
    // the entries are kept and shown again, not made anew.
    function test_theSubmenuFollowsThePlaylistItIsOpenedOn() {
        const stack = makeStack(treeNodes, extra);
        const page = stack.currentItem;
        let menu = rightClickRow(page, "Warm Up");
        const compareMenu = findChild(page, "compareToMenu");
        compare(shape(compareMenu), "Sets[Peak, Deep[Late]], Sets/Solo, Held Playlist");
        menu.close();
        tryCompare(menu, "visible", false);
        menu = rightClickRow(page, "Sets/Solo");
        compare(shape(compareMenu), "Sets[Peak, Warm Up, Deep[Late]], Held Playlist");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // With no other playlist on the stick there is nothing to compare to.
    function test_noOtherPlaylistNoCompare() {
        const stack = makeStack([], "");
        const page = stack.currentItem;
        const menu = rightClickRow(page, "Held Playlist");
        const top = topEntries(menu);
        compare(top.indexOf("compareToMenu"), -1, top.join(", "));
        verify(top.indexOf("openPlaylistPopupItem") >= 0, top.join(", "));
        menu.close();
        tryCompare(menu, "visible", false);
    }
}
