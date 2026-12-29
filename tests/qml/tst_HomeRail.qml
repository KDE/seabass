// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "../../src/gui/qml/common/HomeModel.js" as HomeModel

// The home screen's rail on its own: what it shows as selected in each
// section, both shapes of stick model, the column and the compact form,
// the keyboard, and sticks arriving and leaving. Screenshots of both
// forms when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "HomeRail"
    width: 900
    height: 600
    visible: true
    when: windowShown

    // The rail on the page's ground, inset by the page margin, so the
    // screenshots show it the way the home page will.
    Component {
        id: frameComponent
        Rectangle {
            id: frame
            property alias rail: rail
            property alias sticks: rail.sticks
            width: 360
            height: 520
            color: Theme.background
            HomeRail {
                id: rail
                x: Theme.pageMargin
                y: Theme.pageMargin
                width: frame.width - 2 * Theme.pageMargin
                sticks: []
            }
        }
    }

    Component {
        id: listModelComponent
        ListModel {}
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    function makeStick(overrides) {
        const s = {label: "MAIN", mountPoint: "/media/MAIN", devicePath: "/dev/sdb1",
                   isSdCard: false, isFolder: false, isBrowsedBackup: false};
        for (const key in overrides) {
            s[key] = overrides[key];
        }
        return s;
    }

    function threeSticks() {
        return [makeStick({}),
                makeStick({label: "CARD", mountPoint: "/media/CARD", devicePath: "/dev/mmcblk0p1", isSdCard: true}),
                makeStick({label: "UNMOUNTED", mountPoint: "", devicePath: "/dev/sdc1"})];
    }

    function makeFrame(sticks, props) {
        // The sticks at creation, as the page hands them over: set
        // afterwards they would all be arriving sticks.
        const frame = createTemporaryObject(frameComponent, testCase, {sticks: sticks});
        verify(frame !== null);
        for (const key in (props || {})) {
            frame.rail[key] = props[key];
        }
        waitForRendering(frame);
        return frame;
    }

    function saveScreenshot(item, name) {
        if (!screenshotDir || screenshotDir.length === 0) {
            return;
        }
        grabImage(item).save(screenshotDir + "/" + name + ".png");
    }

    function text(entry) {
        return findChild(entry, "railText");
    }

    // At 8 bits a channel, which is what the screen gets: Theme's mixed
    // colours carry more precision than that, and two routes to the same
    // colour can differ below it.
    function sameColor(a, b) {
        return Qt.colorEqual(String(a), String(b));
    }

    // An unselected row shades, and a mounted stick offers its eject,
    // with the pointer over its name (under org.kde.desktop a Label has a
    // HoverHandler of its own, which a MouseArea's hover can lose to).
    function test_aRowShadesUnderItsName() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/CARD"});
        const main = findChild(frame.rail, "railStick:/media/MAIN");
        const pill = findChild(main, "railPill");
        verify(sameColor(pill.color, "transparent"));
        const name = text(main);
        mouseMove(name, 4, name.height / 2);
        tryVerify(() => sameColor(pill.color, Theme.rowHover), 1000, "shaded under the name: " + pill.color);
        if (main.ejectable) {
            verify(findChild(main, "railEject").visible, "the eject is offered");
        }
        mouseMove(frame, 1, frame.height - 1);
        tryVerify(() => sameColor(pill.color, "transparent"), 1000, "not once the pointer has gone");
    }

    // The selected stick is the one row drawn on the group background in
    // full-strength DemiBold text; every other row is muted and plain.
    function test_selectedStickIsDrawnAsSelected() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/CARD"});
        const rail = frame.rail;
        const main = findChild(rail, "railStick:/media/MAIN");
        const card = findChild(rail, "railStick:/media/CARD");
        const unmounted = findChild(rail, "railStick:/dev/sdc1");
        verify(main !== null && card !== null, "every row is named by its key");
        verify(unmounted !== null, "an unmounted stick is named by its device");

        compare(card.selected, true);
        verify(sameColor(findChild(card, "railPill").color, Theme.groupBackground));
        verify(sameColor(text(card).color, Theme.text));
        compare(text(card).font.weight, Font.DemiBold);

        for (const other of [main, unmounted]) {
            compare(other.selected, false);
            verify(sameColor(text(other).color, Theme.textMuted));
            compare(text(other).font.weight, Font.Normal);
            verify(sameColor(findChild(other, "railPill").color, "transparent"));
        }
        // The selected stick is marked the way the selected tool is: the
        // accent bar and an accent icon, not the pill alone.
        compare(findChild(card, "railAccentBar").visible, true);
        verify(sameColor(findChild(card, "railIcon").color, Theme.accent), "the selected stick's icon is accent");
        for (const other of [main, unmounted]) {
            compare(findChild(other, "railAccentBar").visible, false);
            verify(sameColor(findChild(other, "railIcon").color, Theme.textMuted));
        }

        rail.selectedStickKey = "/dev/sdc1";
        compare(card.selected, false);
        compare(unmounted.selected, true);
        saveScreenshot(frame, "home-rail-column");
    }

    // The selected tool: group background, DemiBold, the accent bar at its
    // left edge and its icon in the accent colour. Exactly one at a time.
    function test_selectedGroupIsDrawnAsSelected() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/MAIN", selectedGroup: "sync"});
        const rail = frame.rail;
        for (const group of ["explore", "sync", "backup", "maintain"]) {
            const entry = findChild(rail, "railGroup:" + group);
            verify(entry !== null, group + " is in the rail");
            const on = group === "sync";
            compare(entry.selected, on, group);
            compare(findChild(entry, "railAccentBar").visible, on, group + "'s accent bar");
            verify(sameColor(text(entry).color, on ? Theme.text : Theme.textMuted), group + "'s text");
            compare(text(entry).font.weight, on ? Font.DemiBold : Font.Normal, group + "'s weight");
        }
        const sync = findChild(rail, "railGroup:sync");
        const bar = findChild(sync, "railAccentBar");
        compare(bar.x, 0, "the bar is at the entry's left edge");
        compare(bar.height, sync.height, "and runs its full height");
        verify(sameColor(bar.color, Theme.accent));
        compare(findChild(rail, "railGroup:explore").text, "Explore");
        compare(findChild(rail, "railGroup:maintain").text, "Maintain");

        rail.selectedGroup = "maintain";
        compare(sync.selected, false);
        compare(findChild(rail, "railGroup:maintain").selected, true);
    }

    // The group icons are the four the design names, and the selected one
    // is drawn in the accent colour.
    function test_groupIcons() {
        const frame = makeFrame([], {selectedGroup: "backup"});
        const expected = {explore: "view-media-track", sync: "exchange-positions",
                          backup: "backup", maintain: "kt-check-data"};
        for (const group in expected) {
            const entry = findChild(frame.rail, "railGroup:" + group);
            compare(entry.iconName, expected[group], group);
            let icon = null;
            const row = text(entry).parent;
            for (let i = 0; i < row.children.length; ++i) {
                const child = row.children[i];
                if (child.visible && child.iconName !== undefined) {
                    icon = child;
                }
            }
            verify(icon !== null, group + " draws its icon");
            compare(icon.iconName, expected[group]);
            verify(sameColor(icon.color, group === "backup" ? Theme.accent : Theme.textMuted), group + "'s icon colour");
            verify(icon.status === Image.Ready, group + "'s icon is a bundled one that loads");
        }
    }

    // The same rows through the other model shape: count and get(i), as
    // the real stick model and a ListModel have.
    // A mounted stick can be ejected from its row: a small glyph, there
    // only under the pointer, whose click ejects and does not select.
    function test_aMountedStickCanBeEjectedFromItsRow() {
        const frame = makeFrame([makeStick({mounted: true}),
                                 makeStick({label: "UNMOUNTED", mountPoint: "", devicePath: "/dev/sdc1",
                                            mounted: false})]);
        const rail = frame.rail ? frame.rail : frame;
        const row = findChild(rail, "railStick:/media/MAIN");
        verify(row !== null);
        const eject = findChild(row, "railEject");
        verify(eject !== null);
        verify(!eject.visible, "not there until the pointer is");
        mouseMove(row, row.width / 3, row.height / 2);
        tryCompare(eject, "visible", true, 2000);

        const ejected = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "stickEjectRequested"});
        const activated = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "stickActivated"});
        mouseClick(eject);
        compare(ejected.count, 1);
        compare(ejected.signalArguments[0][0], "/dev/sdb1");
        compare(activated.count, 0, "ejecting is not selecting");

        // A stick that is not mounted has nothing to eject.
        const other = findChild(rail, "railStick:/dev/sdc1");
        mouseMove(other, other.width / 3, other.height / 2);
        wait(150);
        verify(!findChild(other, "railEject").visible);
    }

    function test_theListModelShape() {
        const model = createTemporaryObject(listModelComponent, testCase);
        for (const s of threeSticks()) {
            model.append(s);
        }
        const frame = makeFrame(model, {selectedStickKey: "/dev/sdc1"});
        const rail = frame.rail;
        compare(HomeModel.rowCount(rail.sticks), 3);
        compare(HomeModel.keyOf(HomeModel.rowAt(rail.sticks, 1)), "/media/CARD");
        verify(rail.hasKey("/dev/sdc1"));
        verify(!rail.hasKey("/media/GONE"));
        const unmounted = findChild(rail, "railStick:/dev/sdc1");
        verify(unmounted !== null);
        compare(unmounted.selected, true);
        compare(text(unmounted).text, "UNMOUNTED");
        compare(findChild(findChild(rail, "railStick:/media/CARD"), "railIcon").iconName, "media-flash-sd-mmc");

        // And the plain array shape answers the same.
        const arrayFrame = makeFrame(threeSticks(), {});
        compare(HomeModel.rowCount(arrayFrame.rail.sticks), 3);
        compare(HomeModel.keyOf(HomeModel.rowAt(arrayFrame.rail.sticks, 2)), "/dev/sdc1");
        verify(arrayFrame.rail.hasKey("/dev/sdc1"));
    }

    Component {
        id: appSettingsComponent
        AppSettingsController {}
    }

    // The rail's groups are the ones the settings accept as the group to
    // remember, in the same order: HomeModel.js on the QML side and
    // AppSettingsController::homeGroupKeys on the C++ side each spell
    // them out once, and this is what keeps the two from drifting.
    function test_theGroupsAreTheOnesTheSettingsAccept() {
        const frame = makeFrame([], {});
        const keys = frame.rail.groups.map((group) => group.key);
        compare(keys.length, 4);
        const settings = createTemporaryObject(appSettingsComponent, testCase);
        compare(JSON.stringify(Array.from(settings.homeGroupKeys)), JSON.stringify(keys));
        for (let i = 0; i < keys.length; ++i) {
            verify(findChild(frame.rail, "railGroup:" + keys[i]) !== null, keys[i] + " is on the rail");
        }
    }

    // A click reports the entry; it does not change the selection itself.
    function test_clicksReportTheEntry() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/MAIN", selectedGroup: "explore"});
        const rail = frame.rail;
        const stickSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "stickActivated"});
        const groupSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "groupActivated"});

        mouseClick(findChild(rail, "railStick:/dev/sdc1"));
        compare(stickSpy.count, 1);
        compare(stickSpy.signalArguments[0][0], "/dev/sdc1");
        compare(rail.selectedStickKey, "/media/MAIN", "the page decides; the rail only reports");

        mouseClick(findChild(rail, "railGroup:backup"));
        compare(groupSpy.count, 1);
        compare(groupSpy.signalArguments[0][0], "backup");
        compare(rail.selectedGroup, "explore");
    }

    // Open Music Folder needs neither a stick nor a library (#458):
    // on the rail with a stick and without, in the column and as a chip,
    // its name whole. It is a thing to do, so it is never "selected".
    function test_thisComputersEntryIsThereWithAndWithoutAStick() {
        const entry = HomeModel.computerEntries()[0];
        for (const compact of [false, true]) {
            for (const sticks of [threeSticks(), []]) {
                const what = sticks.length + " sticks, " + (compact ? "chips" : "column");
                const frame = makeFrame(sticks, {compact: compact});
                frame.width = compact ? 640 : 2 * Theme.pageMargin + Theme.homeRailWidth;
                waitForRendering(frame);
                const rail = frame.rail;
                const row = findChild(rail, "railComputer:playFolder");
                verify(row !== null, what);
                compare(row.visible, true, what);
                compare(text(row).text, "Open Music Folder…");
                compare(text(row).truncated, false, what + ": the name is not cut");
                verify(row.x + row.width <= rail.width, what + ": inside the rail");
                verify(row.y > findChild(rail, "railGroup:maintain").y, what + ": below the tools");
                const computerSpy = createTemporaryObject(spyComponent, testCase,
                    {target: rail, signalName: "computerActivated"});
                const groupSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "groupActivated"});
                mouseClick(row);
                compare(computerSpy.count, 1, what);
                compare(computerSpy.signalArguments[0][0], entry.key);
                compare(groupSpy.count, 0, what + ": no group is chosen by it");
                compare(row.selected, false);
            }
        }
        compare(entry.description, "Listen to the music on this computer. Nothing in the folder is changed.");
    }

    // The column: every entry the rail's full width, one under the other,
    // the sticks above the tools, and every line of text on one inset.
    function test_theColumnForm() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/MAIN"});
        const rail = frame.rail;
        compare(rail.implicitWidth, Theme.scaled(200));
        const names = ["railSticksLabel", "railStick:/media/MAIN", "railStick:/media/CARD", "railStick:/dev/sdc1",
                       "railToolsLabel", "railGroup:explore", "railGroup:sync", "railGroup:backup", "railGroup:maintain",
                       "railComputerLabel", "railComputer:playFolder"];
        let lastBottom = -1;
        for (const name of names) {
            const item = findChild(rail, name);
            verify(item !== null, name);
            compare(item.x, 0, name + " starts on the rail's left edge");
            compare(item.width, rail.width, name + " is the rail's width");
            verify(item.y >= lastBottom, name + " is below the one before");
            lastBottom = item.y + item.height;
        }
        compare(findChild(rail, "railNoSticks").visible, false);
        // One text line: the labels' text and every entry's text start at
        // the same inset from the rail's edge.
        const labelInset = findChild(rail, "railSticksLabel").leftPadding;
        compare(labelInset, Theme.crumbTextInset);
        const stickIcon = findChild(findChild(rail, "railStick:/media/MAIN"), "railIcon");
        compare(stickIcon.mapToItem(rail, 0, 0).x, labelInset, "a stick's icon starts on the text line");
        const toolRow = text(findChild(rail, "railGroup:sync")).parent;
        compare(toolRow.mapToItem(rail, 0, 0).x, labelInset, "a tool's icon starts on the text line");
        const computerRow = text(findChild(rail, "railComputer:playFolder")).parent;
        compare(computerRow.mapToItem(rail, 0, 0).x, labelInset, "this computer's entry starts on the text line");
        verify(rail.implicitHeight > 0);
        compare(rail.implicitHeight, lastBottom);
    }

    // Narrow window: a grid of chips, the sticks first, then the four
    // groups, each section starting on a new line under its label. Two
    // columns when two chips as wide as the widest fit side by side, each
    // chip filling its column with its text on the left after its icon.
    function test_theCompactForm() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/MAIN", selectedGroup: "sync", compact: true});
        frame.width = 640;
        waitForRendering(frame);
        const rail = frame.rail;
        compare(rail.chipColumns, 2);
        const main = findChild(rail, "railStick:/media/MAIN");
        const card = findChild(rail, "railStick:/media/CARD");
        const unmounted = findChild(rail, "railStick:/dev/sdc1");
        const explore = findChild(rail, "railGroup:explore");
        const sync = findChild(rail, "railGroup:sync");
        const backup = findChild(rail, "railGroup:backup");
        const maintain = findChild(rail, "railGroup:maintain");
        const cell = Math.floor((rail.width - Theme.tightSpacing) / 2);
        for (const chip of [main, card, unmounted, explore, sync, backup, maintain]) {
            compare(chip.width, cell, chip.objectName + " fills its column");
            verify(chip.x + chip.width <= rail.width, chip.objectName + " stays inside the rail");
            compare(Math.round(text(chip).parent.mapToItem(chip, 0, 0).x), Math.round(Theme.crumbTextInset),
                    chip.objectName + "'s icon and text start on the left");
        }
        compare(main.x, 0);
        compare(card.y, main.y, "two sticks to a row");
        compare(card.x, cell + Theme.tightSpacing, "the second in the second column");
        compare(unmounted.x, 0, "the third starts the next row");
        verify(unmounted.y > main.y);
        verify(explore.y > unmounted.y + unmounted.height, "the tools come after the sticks");
        compare(explore.x, 0, "the tools start their own line");
        compare(sync.y, explore.y);
        compare(sync.x, card.x, "the columns line up across the two sections");
        compare(backup.x, 0);
        verify(backup.y > explore.y);
        compare(maintain.y, backup.y);
        compare(findChild(rail, "railToolsLabel").width, rail.width, "each label takes a line of its own");
        compare(findChild(card, "railPill").border.width, 1, "an unselected chip has an edge");
        compare(findChild(main, "railPill").border.width, 0, "the selected one is its fill");
        compare(findChild(sync, "railAccentBar").visible, true);
        saveScreenshot(frame, "home-rail-compact");

        // Two of the widest chip side by side decide it, at the pixel.
        frame.width = 2 * rail.widestChip + Theme.tightSpacing + 2 * Theme.pageMargin;
        waitForRendering(frame);
        compare(rail.chipColumns, 2, "room for exactly two of the widest");
        frame.width -= 1;
        waitForRendering(frame);
        compare(rail.chipColumns, 1, "a pixel short of two");
        let lastBottom = -1;
        for (const chip of [main, card, unmounted, explore, sync, backup, maintain]) {
            compare(chip.x, 0, chip.objectName + " is in the one column");
            compare(chip.width, rail.width, chip.objectName + " fills it");
            verify(chip.y >= lastBottom, chip.objectName + " is below the one before");
            lastBottom = chip.y + chip.height;
        }
        saveScreenshot(frame, "home-rail-compact-narrow");

        // A long stick name widens every chip's claim: one column, even in
        // a rail that took two for the short names.
        frame.width = 640;
        waitForRendering(frame);
        compare(rail.chipColumns, 2);
        frame.sticks = [makeStick({label: "A STICK WITH A VERY LONG NAME INDEED, TOO LONG TO SHARE"})];
        waitForRendering(frame);
        verify(2 * rail.widestChip + Theme.tightSpacing > rail.width, "the long name is wider than half the rail");
        compare(rail.chipColumns, 1);
        // Never in the column form.
        rail.compact = false;
        compare(rail.chipColumns, 1);
    }

    // No stick: one muted line where the sticks were, the tools as ever,
    // and no tab stop on a section with nothing in it.
    function test_noSticks() {
        const frame = makeFrame([], {selectedGroup: "backup"});
        const rail = frame.rail;
        const none = findChild(rail, "railNoSticks");
        compare(none.visible, true);
        compare(none.text, "No USB sticks detected");
        verify(sameColor(none.color, Theme.textMuted));
        compare(findChild(rail, "railGroup:backup").selected, true);
        compare(findChild(rail, "railStickKeys").activeFocusOnTab, false);
        compare(findChild(rail, "railToolKeys").activeFocusOnTab, true);
        verify(findChild(rail, "railToolsLabel").y > none.y);
        saveScreenshot(frame, "home-rail-no-sticks");

        // A null model (no controller yet) is the same, not an error.
        rail.sticks = null;
        compare(HomeModel.rowCount(rail.sticks), 0);
        compare(none.visible, true);
    }

    // Tab reaches the sticks, then the tools, then this computer. Up and Down move a cursor
    // that starts on the selected entry and stops at the ends; Enter and
    // Space activate what is under it.
    function test_keyboard() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/CARD", selectedGroup: "sync"});
        const rail = frame.rail;
        const stickKeys = findChild(rail, "railStickKeys");
        const toolKeys = findChild(rail, "railToolKeys");
        const stickSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "stickActivated"});
        const groupSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "groupActivated"});

        stickKeys.forceActiveFocus();
        verify(stickKeys.activeFocus);
        compare(stickKeys.cursor, 1, "the cursor starts on the selected stick");
        compare(findChild(findChild(rail, "railStick:/media/CARD"), "railCursor").visible, true);
        keyClick(Qt.Key_Down);
        compare(stickKeys.cursor, 2);
        compare(findChild(findChild(rail, "railStick:/dev/sdc1"), "railCursor").visible, true);
        compare(findChild(findChild(rail, "railStick:/media/CARD"), "railCursor").visible, false);
        keyClick(Qt.Key_Down);
        compare(stickKeys.cursor, 2, "and stops at the end");
        compare(stickSpy.count, 0, "moving is not choosing");
        keyClick(Qt.Key_Return);
        compare(stickSpy.count, 1);
        compare(stickSpy.signalArguments[0][0], "/dev/sdc1");
        keyClick(Qt.Key_Up);
        keyClick(Qt.Key_Up);
        keyClick(Qt.Key_Up);
        compare(stickKeys.cursor, 0);
        keyClick(Qt.Key_Space);
        compare(stickSpy.signalArguments[1][0], "/media/MAIN");

        keyClick(Qt.Key_Tab);
        verify(toolKeys.activeFocus, "Tab goes from the sticks to the tools");
        compare(findChild(findChild(rail, "railStick:/media/MAIN"), "railCursor").visible, false,
                "the sticks' cursor goes with their focus");
        compare(toolKeys.cursor, 1, "the cursor starts on the selected tool");
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Enter);
        compare(groupSpy.count, 1);
        compare(groupSpy.signalArguments[0][0], "backup");
        // The third section, and back.
        const computerSpy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "computerActivated"});
        keyClick(Qt.Key_Tab);
        verify(findChild(rail, "railComputerKeys").activeFocus, "Tab goes from the tools to this computer");
        compare(findChild(findChild(rail, "railComputer:playFolder"), "railCursor").visible, true);
        keyClick(Qt.Key_Return);
        compare(computerSpy.count, 1);
        keyClick(Qt.Key_Backtab);
        verify(toolKeys.activeFocus);
        toolKeys.cursor = 2;
        // Left and Right belong to the chip grid only.
        keyClick(Qt.Key_Right);
        compare(toolKeys.cursor, 2);
        // The grid, two columns: Explore Sync / Backup Maintain. Left and
        // Right move between the columns of a row and stop at its ends;
        // Up and Down move a row, and stay in the section.
        rail.compact = true;
        waitForRendering(frame);
        compare(rail.chipColumns, 2);
        compare(toolKeys.columns, 2);
        keyClick(Qt.Key_Right);
        compare(toolKeys.cursor, 3, "Backup to Maintain, across the row");
        keyClick(Qt.Key_Right);
        compare(toolKeys.cursor, 3, "the row ends at Maintain");
        keyClick(Qt.Key_Left);
        compare(toolKeys.cursor, 2);
        keyClick(Qt.Key_Left);
        compare(toolKeys.cursor, 2, "and starts at Backup");
        keyClick(Qt.Key_Up);
        compare(toolKeys.cursor, 0, "Up goes to Explore, above Backup");
        keyClick(Qt.Key_Up);
        compare(toolKeys.cursor, 0, "and no further");
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Down);
        compare(toolKeys.cursor, 3, "Down goes from Sync to Maintain");
        keyClick(Qt.Key_Down);
        compare(toolKeys.cursor, 3, "and no further: the sticks are another section");
        saveScreenshot(frame, "home-rail-keyboard");

        // Three sticks in two columns: Down from the second lands on the
        // third, the shorter row's only chip.
        keyClick(Qt.Key_Backtab);
        verify(stickKeys.activeFocus);
        compare(stickKeys.columns, 2);
        stickKeys.cursor = 1;
        keyClick(Qt.Key_Down);
        compare(stickKeys.cursor, 2);
        keyClick(Qt.Key_Right);
        compare(stickKeys.cursor, 2, "nothing beside it");
        keyClick(Qt.Key_Up);
        compare(stickKeys.cursor, 0);

        // One column: Left and Right have nowhere to go.
        frame.width = 2 * rail.widestChip + Theme.tightSpacing + 2 * Theme.pageMargin - 1;
        waitForRendering(frame);
        compare(stickKeys.columns, 1);
        keyClick(Qt.Key_Right);
        compare(stickKeys.cursor, 0);
        keyClick(Qt.Key_Down);
        compare(stickKeys.cursor, 1, "Down is the next chip in one column");
    }

    // A stick plugged in arrives visibly; one pulled out shrinks away. The
    // rows there from the start do not animate, and a model replacing
    // itself with the same sticks is not an arrival or a departure.
    function test_sticksArriveAndLeave() {
        const model = createTemporaryObject(listModelComponent, testCase);
        model.append(makeStick({}));
        const frame = makeFrame(model, {selectedStickKey: "/media/MAIN"});
        const rail = frame.rail;
        const main = findChild(rail, "railStick:/media/MAIN");
        compare(main.opacity, 1, "a stick present from the start is simply there");
        compare(main.scale, 1);

        model.append(makeStick({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdd1"}));
        const arrived = findChild(rail, "railStick:/media/NEW");
        verify(arrived !== null);
        verify(arrived.opacity < 1, "an arriving stick fades in");
        tryCompare(arrived, "opacity", 1, Theme.arrivalTransitionDuration * 4);
        tryCompare(arrived, "scale", 1, Theme.arrivalTransitionDuration * 4);

        const newY = arrived.y;
        model.remove(0);
        const ghost = findChild(rail, "railStickLeaving:/media/MAIN");
        verify(ghost !== null, "a leaving stick is shown going");
        compare(ghost.text, "MAIN");
        compare(ghost.selected, true, "as it was drawn");
        tryVerify(() => findChild(rail, "railStickLeaving:/media/MAIN") === null,
                  Theme.departureTransitionDuration * 6, "and is gone once it has");
        tryVerify(() => arrived.y < newY, Theme.arrivalTransitionDuration * 4, "the row below moves up");

        // Mounting changes a row's key from its device to its mount point:
        // the same stick, so nothing arrives.
        model.append(makeStick({label: "LATE", mountPoint: "", devicePath: "/dev/sde1"}));
        const late = findChild(rail, "railStick:/dev/sde1");
        tryCompare(late, "opacity", 1, Theme.arrivalTransitionDuration * 4);
        model.setProperty(1, "mountPoint", "/media/LATE");
        compare(late.objectName, "railStick:/media/LATE");
        compare(late.opacity, 1);
    }

    // A stick is known by two keys over its life, its device path until
    // it is mounted and its mount point after: pulling it forgets both,
    // so plugging it in again is an arrival, however it was keyed when
    // it went.
    function test_aRepluggedStickArrivesAgain() {
        const model = createTemporaryObject(listModelComponent, testCase);
        model.append(makeStick({}));
        const frame = makeFrame(model, {selectedStickKey: "/media/MAIN"});
        const rail = frame.rail;

        model.append(makeStick({label: "PLUG", mountPoint: "", devicePath: "/dev/sdg1"}));
        const plugged = findChild(rail, "railStick:/dev/sdg1");
        verify(plugged.opacity < 1, "plugged in: it arrives");
        tryCompare(plugged, "opacity", 1, Theme.arrivalTransitionDuration * 4);
        model.setProperty(1, "mountPoint", "/media/PLUG");
        compare(plugged.objectName, "railStick:/media/PLUG");
        model.remove(1);
        tryVerify(() => findChild(rail, "railStickLeaving:/media/PLUG") === null,
                  Theme.departureTransitionDuration * 6, "pulled: it has gone");

        model.append(makeStick({label: "PLUG", mountPoint: "", devicePath: "/dev/sdg1"}));
        const again = findChild(rail, "railStick:/dev/sdg1");
        verify(again !== null);
        verify(again.opacity < 1, "plugged in again under its device key: it arrives again");
        tryCompare(again, "opacity", 1, Theme.arrivalTransitionDuration * 4);

        // And the other way round: unmounted before it is pulled, then
        // mounted by the system as it comes back.
        model.setProperty(1, "mountPoint", "/media/PLUG");
        model.setProperty(1, "mountPoint", "");
        model.remove(1);
        tryVerify(() => findChild(rail, "railStickLeaving:/dev/sdg1") === null,
                  Theme.departureTransitionDuration * 6, "pulled again: gone");
        model.append(makeStick({label: "PLUG", mountPoint: "/media/PLUG", devicePath: "/dev/sdg1"}));
        verify(findChild(rail, "railStick:/media/PLUG").opacity < 1,
               "back already mounted, under the key it had before: it arrives");
    }

    // A stick comes or goes right after a turn of the wheel, before the
    // rail has moved (#601): the rail comes to rest, and the next click
    // counts. It stayed "moving" for good, and that click only ended it.
    function test_aStickRightAfterAWheelTurn_data() {
        const stick = makeStick({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdd1"});
        return [{tag: "arrives", change: (model) => model.append(stick)},
                {tag: "leaves", change: (model) => model.remove(2)}];
    }
    function test_aStickRightAfterAWheelTurn(data) {
        const model = createTemporaryObject(listModelComponent, testCase);
        for (const stick of threeSticks()) {
            model.append(stick);
        }
        const rail = makeFrame(model, {height: 150}).rail;
        const view = findChild(rail, "homeRailView");
        const flow = findChild(rail, "railStick:/media/MAIN").parent;
        const turn = () => mouseWheel(view, view.width / 2, view.height / 2, 0, -120);

        // One turn with nothing coming or going: how far it goes.
        turn();
        tryCompare(view, "moving", false);
        const way = view.contentY;
        verify(way > 0, "the wheel scrolls the rail");
        view.contentY = 0;
        waitForRendering(rail);

        const height = view.contentHeight;
        turn();
        compare(view.moving, true, "the turn has begun");
        compare(view.contentY, 0, "and nothing has moved yet");
        data.change(model);
        // Now, not at the next frame, when the rail may have moved.
        flow.forceLayout();
        verify(view.contentHeight !== height, "the rail has another height");
        compare(view.contentY, 0);
        tryCompare(view, "moving", false);

        const spy = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "stickActivated"});
        const inView = (entry) => {
            const top = entry.mapToItem(view, 0, 0).y;
            return top >= 0 && top + entry.height <= view.height;
        };
        const entry = ["/media/MAIN", "/media/CARD"].map((key) => findChild(rail, "railStick:" + key)).find(inView);
        verify(entry, "a stick is in view");
        mouseClick(entry);
        compare(spy.count, 1, "the first click counts");

        const from = view.contentY;
        verify(view.contentHeight - view.height - from > way, "there is room for another turn");
        turn();
        tryCompare(view, "moving", false);
        compare(view.contentY - from, way, "and a turn goes its full way");
    }

    function test_aReplacedArrayIsNotAnArrival() {
        const frame = makeFrame(threeSticks(), {selectedStickKey: "/media/MAIN"});
        const rail = frame.rail;
        rail.sticks = threeSticks();
        compare(findChild(rail, "railStickLeaving:/media/MAIN"), null, "nothing left");
        const main = findChild(rail, "railStick:/media/MAIN");
        compare(main.opacity, 1, "nothing arrived");

        // But a stick that is new in the replacement did arrive.
        const more = threeSticks();
        more.push(makeStick({label: "FOURTH", mountPoint: "/media/FOURTH", devicePath: "/dev/sdf1"}));
        rail.sticks = more;
        verify(findChild(rail, "railStick:/media/FOURTH").opacity < 1);
    }

    function musicFolder(path, over) {
        return Object.assign({path: path, name: path.split("/").pop(), detail: "", there: true}, over || {});
    }

    // Each open music folder has a row above "Open Music Folder…" (#553):
    // a click opens it, its cross closes it and nothing else.
    function test_openMusicFoldersHaveARowEach() {
        const lengthy = "/home/dj/A very long name of a folder with all the music of the last ten years in it, what came after, and all that was there before those ten years began";
        const entries = HomeModel.musicEntries([musicFolder("/home/dj/Music", {detail: "dj"}),
            musicFolder("/media/dj/USB disk/Music", {detail: "USB disk", there: false}), musicFolder(lengthy)], true);
        for (const compact of [false, true]) {
            const what = compact ? "chips: " : "column: ";
            const frame = makeFrame(threeSticks(), {compact: compact, musicEntries: entries});
            frame.width = compact ? 640 : 2 * Theme.pageMargin + Theme.homeRailWidth;
            waitForRendering(frame);
            const rail = frame.rail;
            const names = ["railComputerLabel", "railComputer:musicFolder:/home/dj/Music",
                "railComputer:musicFolder:/media/dj/USB disk/Music", "railComputer:musicFolder:" + lengthy,
                "railComputer:droppedMusic", "railComputer:playFolder"];
            let before = null;
            for (const name of names) {
                const item = findChild(rail, name);
                verify(item !== null && item.visible, what + name);
                verify(item.x + item.width <= rail.width + 0.5, what + name + " is inside the rail");
                if (before !== null) {
                    verify(item.y > before.y || item.x > before.x, what + name + " is after the one before");
                }
                before = item;
            }
            const here = findChild(rail, names[1]);
            const gone = findChild(rail, names[2]);
            compare(here.height === findChild(rail, "railComputer:playFolder").height, compact, what + "heights");
            compare(text(here).text, "Music (dj)");
            compare(text(gone).text, "Music (USB disk)");
            compare(text(findChild(rail, names[3])).truncated, true, what + "a long name is cut");
            compare(text(findChild(rail, names[4])).text, "Dropped Music");
            compare(here.tip, "/home/dj/Music");
            compare(gone.tip, "/media/dj/USB disk/Music\nThis folder is not there right now. It may have been moved, "
                    + "or its drive may not be connected.");
            verify(text(gone).parent.opacity < 1, "it is greyed");
            compare(text(here).parent.opacity, 1);
            for (const name of names.slice(1, 5)) {
                verify(findChild(rail, name).closable, name);
            }
            compare(findChild(rail, "railComputer:playFolder").closable, false);

            const opened = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "computerActivated"});
            const closed = createTemporaryObject(spyComponent, testCase,
                {target: rail, signalName: "computerCloseRequested"});
            mouseClick(gone, 20, gone.height / 2);
            compare(opened.count, 1);
            compare(HomeModel.folderOfKey(opened.signalArguments[0][0]), "/media/dj/USB disk/Music");
            compare(closed.count, 0);
            const cross = findChild(here, "railClose");
            mouseMove(rail, 1, 1);
            tryCompare(cross, "visible", false);
            mouseMove(here, 20, here.height / 2);
            tryCompare(cross, "visible", true);
            const texts = text(here);
            verify(texts.mapToItem(here, texts.width, 0).x <= cross.x + 1, what + "the name ends before the cross");
            mouseClick(cross);
            compare(opened.count, 1, "the cross does not open it");
            compare(closed.count, 1);
            compare(closed.signalArguments[0][0], HomeModel.folderKey("/home/dj/Music"));
            compare(cross.Accessible.name, "Close Music Folder: Music (dj)");
            saveScreenshot(frame, "home-rail-music-folders" + (compact ? "-chips" : ""));
        }
        compare(HomeModel.folderOfKey("droppedMusic"), "");
        compare(HomeModel.folderOfKey("playFolder"), "");
        compare(HomeModel.musicEntries(undefined, false).length, 0);
    }

    // Tab goes on from an open folder to its cross.
    function test_theCrossByKeyboard() {
        const frame = makeFrame(threeSticks(), {musicEntries: HomeModel.musicEntries(
            [musicFolder("/a"), musicFolder("/b")], false)});
        const rail = frame.rail;
        const keys = findChild(rail, "railComputerKeys");
        const closeKey = findChild(rail, "railComputerCloseKey");
        const closed = createTemporaryObject(spyComponent, testCase,
            {target: rail, signalName: "computerCloseRequested"});
        const opened = createTemporaryObject(spyComponent, testCase, {target: rail, signalName: "computerActivated"});
        keys.forceActiveFocus();
        keyClick(Qt.Key_Down);
        const cross = findChild(findChild(rail, "railComputer:musicFolder:/b"), "railClose");
        compare(cross.visible, true, "seen on the entry the cursor is on");
        compare(findChild(cross, "railCloseCursor").visible, false);
        keyClick(Qt.Key_Tab);
        compare(closeKey.activeFocus, true);
        compare(closeKey.Accessible.name, "Close Music Folder: b");
        compare(findChild(cross, "railCloseCursor").visible, true);
        keyClick(Qt.Key_Return);
        compare(closed.count, 1);
        compare(closed.signalArguments[0][0], HomeModel.folderKey("/b"));
        compare(opened.count, 0);
        compare(keys.activeFocus, true, "the keyboard stays in the list");
        rail.musicEntries = HomeModel.musicEntries([musicFolder("/a")], false);
        keys.cursor = 1;  // Open Music Folder…, which has no cross
        compare(closeKey.activeFocusOnTab, false);
        keyClick(Qt.Key_Space);
        compare(opened.signalArguments[0][0], "playFolder");
    }

    // Just a music player (#553): this computer's entry alone, and the rest
    // back when that ends.
    function test_justAPlayerHasThisComputerAlone() {
        for (const compact of [false, true]) {
            const rail = makeFrame(threeSticks(), {compact: compact}).rail;
            const gone = ["railSticksLabel", "railToolsLabel", "railStick:/media/MAIN", "railGroup:explore",
                          "railGroup:sync", "railGroup:backup", "railGroup:maintain"];
            rail.justPlayer = true;
            waitForRendering(rail);
            for (const name of gone.concat(["railNoSticks"])) {
                const item = findChild(rail, name);
                verify(item === null || !item.visible, name + " is not shown");
            }
            compare(findChild(rail, "railComputer:playFolder").visible, true);
            compare(findChild(rail, "railComputerLabel").y, 0, "no gap where the rest was");
            compare(findChild(rail, "railToolKeys").activeFocusOnTab, false);
            compare(findChild(rail, "railStickKeys").activeFocusOnTab, false);

            rail.justPlayer = false;
            waitForRendering(rail);
            for (const name of gone) {
                compare(findChild(rail, name).visible, true, name + " is back");
            }
        }
    }
}
