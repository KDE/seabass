// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

// The picker's keys: Space ticks the current row's box, what the boxes say and why,
// and the row thumbnails. The popup, its rows and the type-ahead filter are
// in tst_PlaylistPickerCombo.qml (split 2026-12-20: one file took up to
// 217 s in a style lane).
TestCase {
    id: testCase
    name: "PlaylistPickerKeys"
    width: 400
    height: 300
    visible: true
    when: windowShown

    property var testModel: [
        { name: "All tracks", count: 42 },
        { name: "Techno", count: 12 },
        { name: "House", count: 8 },
    ]

    Component {
        id: comboComponent
        PlaylistPickerCombo {}
    }

    // No static target -- each test that needs it points this at whatever
    // combo it just created (createTemporaryObject()'d instances don't
    // exist yet when this component tree is built).
    SignalSpy {
        id: pickedSpy
        signalName: "playlistPicked"
    }

    // A regression guard for exactly today's bug: redeclaring a property
    // ComboBox already owns (`model` is FINAL in Qt 6's QQC2) fails object
    // creation outright. This alone would have caught it -- no click
    // needed, just instantiation.
    readonly property var crateModel: ["All tracks", "Peak Time", "Warmup", "Deep House", "Peaky", "Techno Peak",
                                      "Afterhours", "Ambient", "Broken Beat", "Warehouse"].map((n, i) => ({name: n, count: i}))

    function openCrates(props) {
        const combo = createTemporaryObject(comboComponent, testCase,
                                            Object.assign({model: crateModel, width: 240}, props || {}));
        mouseClick(combo);
        tryVerify(() => combo.popup.opened, 3000, "opens");
        return combo;
    }

    function type(text) {
        for (const c of text) {
            keyClick(c);
        }
    }

    function shownNames(combo) {
        return combo.shownRows.map(i => combo.textAt(i)).join(", ");
    }

    function currentName(combo) {
        const list = combo.popup.contentItem;
        return list.currentIndex < 0 ? "" : combo.textAt(combo.shownRows[list.currentIndex]);
    }

    property var ticked: ({})
    property var offBoxes: []
    property int tickRevision: 0
    SignalSpy {
        id: toggledSpy
        signalName: "playlistCheckToggled"
    }
    function openCheckable(props) {
        testCase.ticked = {};
        testCase.offBoxes = [];
        const combo = openCrates(Object.assign({
            checkable: true,
            checkStateOf: name => testCase.tickRevision >= 0 && testCase.ticked[name] ? Qt.Checked : Qt.Unchecked,
            checkEnabledFor: name => testCase.offBoxes.indexOf(name) < 0,
        }, props || {}));
        combo.checkRevision = Qt.binding(() => testCase.tickRevision);
        combo.playlistCheckToggled.connect((name, checked) => {
            testCase.ticked[name] = checked;
            ++testCase.tickRevision;
        });
        toggledSpy.target = combo;
        toggledSpy.clear();
        pickedSpy.target = combo;
        pickedSpy.clear();
        return combo;
    }
    function rowNamed(combo, name) {
        const list = combo.popup.contentItem;
        let found = null;
        tryVerify(() => {
            for (let i = 0; i < list.count; ++i) {
                const row = list.itemAtIndex(i);
                if (row !== null && row.name === name) {
                    found = row;
                    return true;
                }
            }
            return false;
        }, 3000, "a row " + name);
        return found;
    }

    function test_enterPicksTheCurrentRow() {
        const combo = openCrates();
        pickedSpy.target = combo;
        pickedSpy.clear();
        type("tech");
        keyClick(Qt.Key_Return);
        compare(pickedSpy.count, 1);
        compare(pickedSpy.signalArguments[0][0], 5, "the model's index, not the filtered list's");
        compare(pickedSpy.signalArguments[0][1].name, "Techno Peak");
        tryVerify(() => !combo.popup.visible, 2000, "and closes");
        compare(combo.typedFilter, "", "the filter goes with it");
    }

    function test_theFilterIsClearedOnReopen() {
        const combo = openCrates();
        type("pe");
        compare(combo.shownRows.length, 3);
        combo.popup.close();
        tryVerify(() => !combo.popup.visible);
        compare(combo.typedFilter, "", "cleared on closing");
        mouseClick(combo);
        tryVerify(() => combo.popup.opened, 3000);
        compare(combo.shownRows.length, 10);
        compare(combo.popup.contentItem.count, 10);
        compare(combo.displayText, "All tracks");
        combo.popup.close();
    }

    function test_spaceTicksTheCurrentRowsBox() {
        const combo = openCheckable();
        keyClick(Qt.Key_Down);
        compare(currentName(combo), "Peak Time");
        keyClick(Qt.Key_Space);
        compare(toggledSpy.count, 1);
        compare(toggledSpy.signalArguments[0][0], "Peak Time");
        compare(toggledSpy.signalArguments[0][1], true);
        compare(rowNamed(combo, "Peak Time").checkState, Qt.Checked);
        compare(findChild(rowNamed(combo, "Peak Time"), "playlistRowCheck").checkState, Qt.Checked);
        compare(combo.typedFilter, "", "Space typed nothing");
        verify(combo.popup.visible, "still open");
        compare(pickedSpy.count, 0, "and picked nothing");
        keyClick(Qt.Key_Space);
        compare(toggledSpy.signalArguments[1][1], false, "Space again unticks");
        compare(rowNamed(combo, "Peak Time").checkState, Qt.Unchecked);
        // A letter still jumps, and Space right after it ticks that row:
        // one letter is no word to type a space into.
        type("w");
        compare(currentName(combo), "Warmup");
        keyClick(Qt.Key_Space);
        compare(toggledSpy.signalArguments[2][0], "Warmup");
        compare(combo.typedFilter, "", "the letter alone filters nothing, and Space added nothing");
        keyClick(Qt.Key_Space);
        compare(toggledSpy.count, 4, "the next Space ticks too");
        compare(toggledSpy.signalArguments[3][0], "Warmup");
        compare(toggledSpy.signalArguments[3][1], false);
        // All tracks' box stands for "".
        keyClick(Qt.Key_Escape);
        combo.popup.close();
        tryVerify(() => !combo.popup.visible);
        mouseClick(combo);
        tryVerify(() => combo.popup.opened, 3000);
        keyClick(Qt.Key_Space);
        compare(toggledSpy.signalArguments[4][0], "", "the first row's box is All tracks'");
        combo.popup.close();
    }

    function test_spaceTypesWithoutBoxes() {
        const combo = openCrates({typeAheadInterval: 2000});
        toggledSpy.target = combo;
        toggledSpy.clear();
        type("p");
        keyClick(Qt.Key_Space);
        type("t");
        compare(combo.typedFilter, "p t");
        compare(toggledSpy.count, 0);
        combo.popup.close();
    }

    function test_aBoxThatIsOffTakesNoClickOrSpace() {
        const combo = openCheckable({checksEnabled: false});
        const row = rowNamed(combo, "Warmup");
        const box = findChild(row, "playlistRowCheck");
        verify(box.visible && !box.enabled);
        mouseClick(box);
        wait(50);
        compare(pickedSpy.count, 0, "the click picks nothing");
        verify(combo.popup.visible, "and leaves the combo open");
        compare(toggledSpy.count, 0);
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Space);
        compare(toggledSpy.count, 0, "Space ticks nothing");
        // One playlist's box off, the others on.
        combo.checksEnabled = true;
        testCase.offBoxes = ["Warmup"];
        combo.checkEnabledFor = name => testCase.offBoxes.indexOf(name) < 0;
        compare(findChild(rowNamed(combo, "Warmup"), "playlistRowCheck").enabled, false);
        mouseClick(findChild(rowNamed(combo, "Warmup"), "playlistRowCheck"));
        wait(50);
        compare(pickedSpy.count, 0);
        compare(toggledSpy.count, 0);
        // The name still picks.
        mouseClick(findChild(rowNamed(combo, "Warmup"), "pickerRowName"));
        tryVerify(() => pickedSpy.count === 1, 3000);
        tryVerify(() => !combo.popup.visible, 3000);
    }

    function test_aBoxSaysItsPlaylistAndState() {
        const combo = openCheckable();
        const box = () => findChild(rowNamed(combo, "Deep House"), "playlistRowCheck");
        compare(box().Accessible.name, "Deep House: no tracks ticked");
        mouseClick(box());
        compare(box().Accessible.name, "Deep House: all tracks ticked");
        compare(findChild(rowNamed(combo, "All tracks"), "playlistRowCheck").Accessible.name,
                "All tracks: no tracks ticked");
        combo.checkStateOf = name => name === "" ? Qt.PartiallyChecked : Qt.Unchecked;
        compare(findChild(rowNamed(combo, "All tracks"), "playlistRowCheck").Accessible.name,
                "All tracks: some tracks ticked");
        combo.popup.close();
    }

    function test_aClickedBoxLeavesTheKeysToTheCombo() {
        const combo = openCheckable({typeAheadInterval: 300});
        const box = findChild(rowNamed(combo, "Deep House"), "playlistRowCheck");
        mouseClick(box);
        compare(toggledSpy.count, 1);
        verify(!box.activeFocus, "the box took no focus");
        type("wa");
        compare(combo.typedFilter, "wa", "the letters reach the combo");
        compare(shownNames(combo), "Warmup, Warehouse");
        compare(currentName(combo), "Warmup");
        wait(450);  // past the type-ahead's pause: Space ticks
        keyClick(Qt.Key_Space);
        compare(toggledSpy.count, 2);
        compare(toggledSpy.signalArguments[1][0], "Warmup", "Space ticks the current row");
        keyClick(Qt.Key_Return);
        compare(pickedSpy.count, 1);
        compare(pickedSpy.signalArguments[0][1].name, "Warmup", "Enter picks it");
        tryVerify(() => !combo.popup.visible, 2000);

        mouseClick(combo);
        tryVerify(() => combo.popup.opened, 3000);
        mouseClick(findChild(rowNamed(combo, "Peak Time"), "playlistRowCheck"));
        keyClick(Qt.Key_Escape);
        tryVerify(() => !combo.popup.visible, 2000, "Escape closes");
        verify(combo.activeFocus, "the focus is the combo's again");
    }

    function test_spaceInANameIsTyped() {
        const combo = openCheckable({typeAheadInterval: 2000});
        type("deep");
        keyClick(Qt.Key_Space);
        type("house");
        compare(combo.typedFilter, "deep house");
        compare(shownNames(combo), "Deep House");
        compare(currentName(combo), "Deep House");
        compare(toggledSpy.count, 0, "nothing ticked");
        combo.typeAheadInterval = 100;
        type("x");  // restarts the pause at the shorter interval
        keyClick(Qt.Key_Backspace);
        wait(250);
        keyClick(Qt.Key_Space);
        compare(toggledSpy.count, 1, "after the pause, Space ticks");
        compare(toggledSpy.signalArguments[0][0], "Deep House");
        combo.popup.close();
    }

    function test_aBoxThatIsOffSaysWhy() {
        const combo = openCheckable({checksEnabled: false, checkOffReason: name => "Unstage first: " + name});
        const box = findChild(rowNamed(combo, "Warmup"), "playlistRowCheck");
        verify(!box.enabled);
        compare(box.ToolTip.text, "Unstage first: Warmup");
        mouseMove(box, box.width / 2, box.height / 2);
        tryVerify(() => box.ToolTip.visible, 3000, "the reason shows on hover");
        tryVerify(() => box.ToolTip.toolTip.visible && box.ToolTip.toolTip.text === "Unstage first: Warmup", 3000);
        mouseMove(findChild(rowNamed(combo, "Warmup"), "pickerRowName"), 5, 5);
        tryVerify(() => !box.ToolTip.visible, 3000, "and goes off the box");
        combo.checkOffReason = name => "";
        compare(box.ToolTip.text, "No tracks of this playlist are ticked. Click to tick them all.");
        combo.checksEnabled = true;
        compare(box.ToolTip.text, "No tracks of this playlist are ticked. Click to tick them all.");
        combo.popup.close();
    }

    function test_aBoxThatIsOffDoesNotFlash() {
        const combo = openCheckable({checksEnabled: false});
        const row = rowNamed(combo, "Warmup");
        const box = findChild(row, "playlistRowCheck");
        mousePress(box);
        verify(!Qt.colorEqual(row.color, Theme.rowPressed), "no pressed shade on the box's press");
        mouseRelease(box);
        const name = findChild(row, "pickerRowName");
        mousePress(name, 5, 5);
        verify(Qt.colorEqual(row.color, Theme.rowPressed), "the name's press shades, as before");
        mouseRelease(name, 5, 5);
        tryVerify(() => !combo.popup.visible, 2000);
    }

    function test_rowsShowThumbnailsWhenTheModelHasThem() {
        const plain = createTemporaryObject(comboComponent, testCase, {model: testModel});
        verify(!plain.showsThumbnails);
        const withThumbs = [
            {name: "All tracks", count: 42, thumbnail: browseFixture.colouredArtworkUrl("#c02020")},
            {name: "Techno", count: 12, thumbnail: ""},
        ];
        const combo = createTemporaryObject(comboComponent, testCase, {model: withThumbs});
        verify(combo.showsThumbnails);
        mouseClick(combo);
        tryVerify(() => combo.popup.visible && combo.popup.contentItem.itemAtIndex(1) !== null);
        const first = combo.popup.contentItem.itemAtIndex(0);
        const second = combo.popup.contentItem.itemAtIndex(1);
        const tile = findChild(first, "playlistThumbnail").parent;
        compare(tile.visible, true);
        compare(findChild(first, "playlistThumbnail").source.toString(), withThumbs[0].thumbnail);
        compare(findChild(second, "playlistThumbnailGlyph").visible, true, "no covers: the neutral tile");
        combo.popup.close();
    }
}
