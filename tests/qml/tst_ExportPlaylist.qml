// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Export Playlist to Another Stick (#347): the playlist menu's entry and
// the stick it offers, and the export page's overview and questions,
// driven by stand-ins.
TestCase {
    id: testCase
    name: "ExportPlaylist"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    PlaybackController {
        id: realPlayback
    }

    AppSettingsController {
        id: realAppSettings
    }

    Component {
        id: scanPageComponent
        ScanPage {}
    }

    // The window's MediaController as exportTargets() asks it: the
    // sticks, each a row of the list.
    Component {
        id: fakeMediaComponent
        QtObject {
            property var rows: []
            readonly property QtObject sticks: QtObject {
                function rowCount() { return rows.length; }
                function get(i) { return rows[i]; }
            }
        }
    }

    readonly property var otherStick: ({
        label: "OTHERSTICK", hasRekordbox: true, rekordboxPath: "/nonexistent/OTHERSTICK/PIONEER",
        hasEngine: true, enginePath: "/nonexistent/OTHERSTICK/Engine Library",
        isBrowsedBackup: false, readOnly: false, mounted: true, isFolder: false})
    readonly property var thisStick: ({
        label: "TESTSTICK", hasRekordbox: true, rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
        hasEngine: true, enginePath: "/nonexistent/TESTSTICK/Engine Library",
        isBrowsedBackup: false, readOnly: false, mounted: true, isFolder: false})
    readonly property var readOnlyStick: ({
        label: "LOCKED", hasRekordbox: true, rekordboxPath: "/nonexistent/LOCKED/PIONEER",
        hasEngine: false, enginePath: "", isBrowsedBackup: false, readOnly: true, mounted: true, isFolder: false})

    function makeScanPage(sticks) {
        realAppSettings.experimentalFeaturesEnabled = true;
        // A library that reads, with nothing in it (see tst_TrackImport).
        browseFixture.holdCues(0);
        const media = createTemporaryObject(fakeMediaComponent, testCase, {rows: sticks});
        const page = createTemporaryObject(scanPageComponent, testCase, {
            width: 880, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings, mediaController: media});
        verify(page !== null);
        waitForRendering(page);
        return page;
    }

    function cleanup() {
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        browseFixture.restore();
    }

    // Only another stick that can take the playlist is offered: not this
    // one, not a read-only one.
    function test_theTargetsAreTheOtherWritableSticks() {
        const page = makeScanPage([testCase.thisStick, testCase.readOnlyStick, testCase.otherStick]);
        const targets = page.exportTargets();
        compare(targets.length, 1);
        compare(targets[0].label, "OTHERSTICK");
        compare(targets[0].rekordboxPath, "/nonexistent/OTHERSTICK/PIONEER");
        compare(targets[0].enginePath, "/nonexistent/OTHERSTICK/Engine Library");
    }

    // The playlist's menu offers the export, the dialog the other stick,
    // and OK asks for the export of that playlist onto it.
    function test_thePlaylistMenuExportsToTheOtherStick() {
        const page = makeScanPage([testCase.thisStick, testCase.otherStick]);
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "exportPlaylistItem");
        compare(item.visible, true);
        compare(item.text, "Export to another stick...");
        item.triggered();
        const dialog = findChild(page, "exportTargetDialog");
        tryCompare(dialog, "opened", true);
        const repeater = findChild(page, "exportTargetRepeater");
        verify(repeater !== null);
        tryCompare(repeater, "count", 1);
        const choice = repeater.itemAt(0);
        compare(choice.objectName, "exportTarget_0");
        compare(choice.text, "OTHERSTICK");
        compare(choice.checked, true);
        dialog.accept();
        compare(requested.count, 1);
        compare(JSON.stringify(requested.signalArguments[0]),
                JSON.stringify({"0": "Peak", "1": "OTHERSTICK", "2": "/nonexistent/OTHERSTICK/PIONEER",
                                "3": "/nonexistent/OTHERSTICK/Engine Library"}));
    }

    // No other stick: the entry is there, greyed out, and says what it needs.
    function test_withoutAnotherStickTheEntryIsDisabledWithATip() {
        const page = makeScanPage([testCase.thisStick]);
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "exportPlaylistItem");
        compare(item.visible, true);
        compare(item.enabled, false);
        compare(item.ToolTip.text, "Plug in a second stick to use this feature");
        // A click on it does nothing: no dialog, no request.
        mouseClick(item);
        compare(findChild(page, "exportTargetDialog").opened, false);
        compare(requested.count, 0);
        menu.close();
    }

    // With another stick the entry is enabled and carries no tip.
    function test_withAnotherStickTheEntryIsEnabledWithoutATip() {
        const page = makeScanPage([testCase.thisStick, testCase.otherStick]);
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "exportPlaylistItem");
        compare(item.visible, true);
        compare(item.enabled, true);
        compare(item.ToolTip.visible, false);
        menu.close();
    }

    Component {
        id: signalSpyComponent
        SignalSpy {}
    }

    // What the page reads of PlaylistExportController, and the calls it
    // makes, kept in `calls`.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property string errorMessage: ""
            property int stagedCount: 0
            property var calls: []
            property var overview: ({
                ready: true, refusal: "", note: "",
                toCopy: 3, onTarget: 2, unsure: 0, differing: 1, leftOut: 0,
                bytesToCopy: 24 * 1000 * 1000, freeBytes: 3 * 1000 * 1000 * 1000, fits: true,
                playlistName: "Peak", targetPlaylist: "Peak", playlistExists: true, existingChoice: "ask", newName: "",
                openQuestions: 2, staged: false,
                rows: [
                    {sourceFile: "/a/Contents/one.mp3", title: "One", artist: "", status: "copy", reason: "",
                     targetFile: "", candidates: [], sourceCueCount: 4, targetCueCount: 0, sourceBpm: 124,
                     targetBpm: 0, choice: "", answered: false},
                    {sourceFile: "/a/Contents/two.mp3", title: "Two", artist: "", status: "differs",
                     reason: "other cues", targetFile: "/b/Contents/two.mp3", candidates: [], sourceCueCount: 5,
                     targetCueCount: 2, sourceBpm: 126, targetBpm: 126, choice: "", answered: false}]
            })
            signal exported()
            function prepare(sr, se, tr, te, playlist) { calls = calls.concat([["prepare", sr, se, tr, te, playlist]]); }
            function setExistingPlaylist(choice, name) {
                calls = calls.concat([["existing", choice, name]]);
                overview = Object.assign({}, overview, {existingChoice: choice,
                                                        openQuestions: overview.openQuestions - 1});
            }
            function setDifferingChoice(file, choice) {
                calls = calls.concat([["differing", file, choice]]);
                overview = Object.assign({}, overview, {
                    differing: 0, onTarget: overview.onTarget + 1, openQuestions: overview.openQuestions - 1,
                    rows: overview.rows.map((row) => row.sourceFile === file
                        ? Object.assign({}, row, {choice: choice, answered: true}) : row)});
            }
            function setUnsureChoice(file, choice) { calls = calls.concat([["unsure", file, choice]]); }
            function setAllDiffering(choice) { calls = calls.concat([["allDiffering", choice]]); }
            function refresh() { calls = calls.concat([["refresh"]]); }
            function cancel() { calls = calls.concat([["cancel"]]); }
            function dropStaged() { calls = calls.concat([["dropStaged"]]); }
        }
    }

    Component {
        id: exportPageComponent
        StackView {
            initialItem: ExportPlaylistPage {
                sourceLabel: "TESTSTICK"
                sourceRekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
                sourceEnginePath: "/nonexistent/TESTSTICK/Engine Library"
                playlist: "Peak"
                targetLabel: "OTHERSTICK"
                targetRekordboxPath: "/nonexistent/OTHERSTICK/PIONEER"
                targetEnginePath: "/nonexistent/OTHERSTICK/Engine Library"
            }
        }
    }

    function makeExportPage() {
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const stack = createTemporaryObject(exportPageComponent, testCase, {width: 1000, height: 800});
        verify(stack !== null);
        const page = stack.currentItem;
        page.controller = controller;
        // The page asked its own controller while the stand-in was not
        // yet there: ask again, as a page shown would.
        page.startExport();
        waitForRendering(page);
        return {page: page, controller: controller};
    }

    function figureText(page, name) {
        const figure = findChild(page, name);
        verify(figure !== null, name);
        return figure.value;
    }

    // The overview's counts, the size to copy and the room on the other
    // stick, and what is asked.
    function test_theOverviewShowsTheCounts() {
        const made = makeExportPage();
        const page = made.page;
        compare(JSON.stringify(made.controller.calls[0]),
                JSON.stringify(["prepare", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library",
                                "/nonexistent/OTHERSTICK/PIONEER", "/nonexistent/OTHERSTICK/Engine Library", "Peak"]));
        compare(figureText(page, "toCopyFigure"), "3");
        compare(findChild(page, "toCopyFigure").label, "to copy (24.0 MB)");
        compare(figureText(page, "freeFigure"), "3.00 GB");
        compare(figureText(page, "onTargetFigure"), "2");
        compare(figureText(page, "unsureFigure"), "0");
        compare(figureText(page, "differingFigure"), "1");
        compare(figureText(page, "leftOutFigure"), "0");
        compare(findChild(page, "exportState").text, "2 questions below to answer before the export can be saved.");
        compare(findChild(page, "existingSection").visible, true);
        compare(findChild(page, "differsSection").visible, true);
        compare(findChild(page, "unsureSection").visible, false);
        compare(findChild(page, "differsSourceSide").text, "TESTSTICK: 5 cues, 126.00 BPM");
        compare(findChild(page, "differsTargetSide").text, "OTHERSTICK: 2 cues, 126.00 BPM");
    }

    // A track on both sticks with other cues is answered with the other
    // stick's track, and the playlist there is added to: the page asks
    // the controller and shows the answers.
    function test_aConflictIsResolved() {
        const made = makeExportPage();
        const page = made.page;
        const keep = findChild(page, "keepTargetButton");
        verify(keep !== null);
        compare(keep.text, "Use OTHERSTICK's Track");
        compare(keep.highlighted, false);
        mouseClick(keep);
        compare(JSON.stringify(made.controller.calls[made.controller.calls.length - 1]),
                JSON.stringify(["differing", "/a/Contents/two.mp3", "keep"]));
        tryCompare(findChild(page, "keepTargetButton"), "highlighted", true);
        compare(figureText(page, "differingFigure"), "0");
        compare(figureText(page, "onTargetFigure"), "3");
        compare(findChild(page, "exportState").text, "1 question below to answer before the export can be saved.");

        const add = findChild(page, "addMissingButton");
        compare(findChild(page, "existingUndoButton").visible, false);
        mouseClick(add);
        compare(JSON.stringify(made.controller.calls[made.controller.calls.length - 1]),
                JSON.stringify(["existing", "add", ""]));
        tryCompare(add, "highlighted", true);
        compare(findChild(page, "existingUndoButton").visible, true);
    }

    // The other stick has a playlist where a folder of it would go: only
    // a new name is offered. A "/" in that name is part of it, as in any
    // title, and the name goes over trimmed.
    function test_aFolderClashAsksForANewName() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistName: "Peak", targetPlaylist: "Sets/Peak", playlistExists: false, nameNeeded: true,
            nameNeededWhy: "Why the name is needed, as the export says it.",
            suggestedName: "Peak"});
        tryCompare(findChild(page, "existingSection"), "visible", true);
        // The page shows the export's own reason and suggested name.
        compare(findChild(page, "existingTitle").text, "Why the name is needed, as the export says it.");
        compare(findChild(page, "addMissingButton").visible, false);
        const field = findChild(page, "newNameField");
        compare(field.text, "Peak");
        const button = findChild(page, "newNameButton");
        compare(button.enabled, true);
        field.text = "   ";
        compare(button.enabled, false);
        field.text = "  Peak/Late  ";
        compare(button.enabled, true);
        mouseClick(button);
        compare(JSON.stringify(made.controller.calls[made.controller.calls.length - 1]),
                JSON.stringify(["existing", "rename", "Peak/Late"]));
    }

    // A new name the export does not take: its reason shows under the
    // field, and goes once the overview has none.
    function test_aRefusedNewNameSaysWhy() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistName: "Peak", targetPlaylist: "Peak", playlistExists: true, nameNeeded: false,
            existingChoice: "rename", newName: "Peak", newNameRefused: "Why the name is not taken."});
        tryCompare(findChild(page, "existingSection"), "visible", true);
        const refused = findChild(page, "newNameRefused");
        compare(refused.visible, true);
        compare(refused.text, "Why the name is not taken.");
        made.controller.overview = Object.assign({}, made.controller.overview, {newNameRefused: ""});
        compare(refused.visible, false);
    }

    // The reason goes once the field reads another name than the one
    // refused, and comes back with that name.
    function test_aRefusedReasonGoesWhenTheNameChanges() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistName: "Peak", targetPlaylist: "Peak", playlistExists: true, nameNeeded: false,
            existingChoice: "rename", newName: "Peak", newNameRefused: "Why the name is not taken."});
        tryCompare(findChild(page, "existingSection"), "visible", true);
        const refused = findChild(page, "newNameRefused");
        const field = findChild(page, "newNameField");
        compare(field.text, "Peak");
        compare(refused.visible, true);
        field.text = "Peak Two";
        compare(refused.visible, false);
        field.text = "Peak ";
        compare(refused.visible, true);
    }

    // A title of ";" alone offers no name with Engine on the other stick:
    // the field is empty and Make a New Playlist waits for one.
    function test_anEmptySuggestionWaitsForAName() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistName: ";", targetPlaylist: ";", playlistExists: false, nameNeeded: true,
            nameNeededWhy: "Why the name is needed, as the export says it.", suggestedName: ""});
        tryCompare(findChild(page, "existingSection"), "visible", true);
        const field = findChild(page, "newNameField");
        const button = findChild(page, "newNameButton");
        compare(field.text, "");
        compare(button.enabled, false);
        field.text = "Peak";
        compare(button.enabled, true);
    }

    // The Ready line names the playlist on the other stick by its whole
    // path, so a folder it goes into is named too.
    function test_readyNamesTheWholeTargetPath() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistName: "Sets/Peak", targetPlaylist: "Sets/Peak", playlistExists: false,
            nameNeeded: false, openQuestions: 0, staged: true});
        tryCompare(findChild(page, "exportState"), "text",
                   "Ready: Export Playlist saves it to OTHERSTICK as “Sets/Peak”, with a backup first.");
    }
}
