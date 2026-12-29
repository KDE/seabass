// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "NarrowWindow.js" as NarrowWindow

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
        label: "OTHERSTICK", libraryId: "id-other", mountPoint: "/nonexistent/OTHERSTICK", hasRekordbox: true, rekordboxPath: "/nonexistent/OTHERSTICK/PIONEER",
        hasEngine: true, enginePath: "/nonexistent/OTHERSTICK/Engine Library",
        isBrowsedBackup: false, readOnly: false, mounted: true, isFolder: false})
    readonly property var thisStick: ({
        label: "TESTSTICK", mountPoint: "/nonexistent/TESTSTICK", hasRekordbox: true, rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
        hasEngine: true, enginePath: "/nonexistent/TESTSTICK/Engine Library",
        isBrowsedBackup: false, readOnly: false, mounted: true, isFolder: false})
    readonly property var readOnlyStick: ({
        label: "LOCKED", mountPoint: "/nonexistent/LOCKED", hasRekordbox: true, rekordboxPath: "/nonexistent/LOCKED/PIONEER",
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
        SystemFontMetrics.generalPointSizeOverride = 0;
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        browseFixture.restore();
        stickSpaceHooks.setNoRoom(false);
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

    // A stick with both libraries, mounted at `place`.
    function stickAt(label, place, more) {
        return Object.assign({}, testCase.otherStick, {label: label, mountPoint: place,
            libraryId: "id " + place,
            rekordboxPath: place + "/PIONEER", enginePath: place + "/Engine Library"}, more ?? {});
    }

    function openMenu(page) {
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        verify(waitForPolish(menu.contentItem));
        return menu;
    }

    function closeMenu(menu) {
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // The export entries shown, in the menu's order.
    function exportEntries(menu) {
        const entries = [];
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (item.visible && (item.objectName ?? "").startsWith("exportTo_")) {
                entries.push(item);
            }
        }
        return entries;
    }

    function exportTexts(menu) {
        return exportEntries(menu).map(item => item.text).join(", ");
    }

    // The playlist's menu exports straight to the other stick, with no
    // picker between.
    function test_thePlaylistMenuExportsToTheOtherStick() {
        const page = makeScanPage([testCase.thisStick, testCase.otherStick]);
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        const menu = openMenu(page);
        compare(findChild(page, "exportPlaylistItem").visible, false, "the greyed entry is for no stick only");
        compare(exportTexts(menu), "Export to OTHERSTICK");
        mouseClick(exportEntries(menu)[0]);
        compare(findChild(page, "exportTargetDialog"), null);
        compare(requested.count, 1);
        compare(JSON.stringify(requested.signalArguments[0]),
                JSON.stringify({"0": "Peak", "1": "OTHERSTICK", "2": "/nonexistent/OTHERSTICK/PIONEER",
                                "3": "/nonexistent/OTHERSTICK/Engine Library", "4": "OTHERSTICK",
                                "5": "id-other"}));
    }

    // An entry each, in the sticks' order, also once one was taken out,
    // came back and another came in before it.
    function test_theEntriesKeepTheSticksOrder() {
        const one = stickAt("ONE", "/nonexistent/ONE");
        const two = stickAt("TWO", "/nonexistent/TWO");
        const three = stickAt("THREE", "/nonexistent/THREE");
        const page = makeScanPage([testCase.thisStick, one, two, three]);
        const menu = openMenu(page);
        compare(exportTexts(menu), "Export to ONE, Export to TWO, Export to THREE");
        // All together, where the greyed entry is when there are none.
        let at = -1;
        for (let i = 0; i < menu.count; ++i) {
            if (menu.itemAt(i) === findChild(page, "exportPlaylistItem").parent) {
                at = i;
            }
        }
        verify(at >= 0);
        exportEntries(menu).forEach((item, i) => compare(menu.itemAt(at + 1 + i), item));
        closeMenu(menu);
        page.mediaController.rows = [three, testCase.thisStick, one];
        openMenu(page);
        compare(exportTexts(menu), "Export to THREE, Export to ONE");
        closeMenu(menu);
        page.mediaController.rows = [two, testCase.thisStick, one, three];
        openMenu(page);
        compare(exportTexts(menu), "Export to TWO, Export to ONE, Export to THREE");
        closeMenu(menu);
    }

    // A click on an entry exports to that stick, whichever it is.
    // Two sticks of one name are two entries, told apart by where they
    // are mounted, and each keeps to its own.
    function test_aClickExportsToThatStick_data() {
        const sticks = [["USB", "/nonexistent/USB"], ["MIDDLE", "/nonexistent/MIDDLE"], ["USB", "/nonexistent/USB1"]];
        return [0, 1, 2].map(i => ({
            tag: sticks[i][1], index: i, label: sticks[i][0], place: sticks[i][1],
            name: sticks[i][0] === "USB" ? "USB (" + sticks[i][1] + ")" : sticks[i][0]}));
    }
    function test_aClickExportsToThatStick(data) {
        const page = makeScanPage([testCase.thisStick, stickAt("USB", "/nonexistent/USB"),
                                   stickAt("MIDDLE", "/nonexistent/MIDDLE"), stickAt("USB", "/nonexistent/USB1")]);
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        const menu = openMenu(page);
        const entries = exportEntries(menu);
        compare(entries.length, 3, exportTexts(menu));
        const item = entries[data.index];
        compare(item.text, "Export to " + data.name);
        verify(item.width >= item.implicitWidth, "the place is not cut off: " + item.width + " of " + item.implicitWidth);
        mouseClick(item);
        compare(requested.count, 1);
        compare(JSON.stringify(requested.signalArguments[0]),
                JSON.stringify({"0": "Peak", "1": data.label, "2": data.place + "/PIONEER",
                                "3": data.place + "/Engine Library", "4": data.name,
                                "5": "id " + data.place}));
    }

    // One of two same-named sticks goes: the other keeps its own entry,
    // now by its label alone.
    function test_aSameNamedStickGoes() {
        const second = stickAt("USB", "/nonexistent/USB1");
        const page = makeScanPage([testCase.thisStick, stickAt("USB", "/nonexistent/USB"), second]);
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        const menu = openMenu(page);
        closeMenu(menu);
        page.mediaController.rows = [testCase.thisStick, second];
        openMenu(page);
        compare(exportTexts(menu), "Export to USB");
        mouseClick(exportEntries(menu)[0]);
        compare(requested.signalArguments[0][2], "/nonexistent/USB1/PIONEER");
    }

    // The other stick has this one's name.
    function test_aStickNamedAsThisOneSaysWhereItIs() {
        const page = makeScanPage([testCase.thisStick, stickAt("TESTSTICK", "/nonexistent/TESTSTICK1")]);
        const menu = openMenu(page);
        compare(exportTexts(menu), "Export to TESTSTICK (/nonexistent/TESTSTICK1)");
        closeMenu(menu);
    }

    // No stick to export to: one greyed entry, and its tooltip says why,
    // a line for each stick that is in.
    function test_withNoTargetTheEntrySaysWhy_data() {
        const bare = {hasRekordbox: false, rekordboxPath: "", hasEngine: false, enginePath: ""};
        const at = (label, more) => testCase.stickAt(label, "/nonexistent/" + label, more);
        return [
            {tag: "no second stick", sticks: [], tip: "Plug in a second stick to use this feature"},
            {tag: "a browsed backup is no stick", sticks: [at("KEPT", {isBrowsedBackup: true})],
             tip: "Plug in a second stick to use this feature"},
            {tag: "no library", sticks: [at("EMPTY", bare)], tip: "EMPTY has no library Seabass can export to"},
            {tag: "write-protected", sticks: [testCase.readOnlyStick], tip: "LOCKED is write-protected"},
            {tag: "not mounted", sticks: [at("AWAY", Object.assign({mounted: false}, bare))], tip: "AWAY is not mounted"},
            {tag: "no permission", sticks: [at("SHUT", Object.assign({libraryAccessDenied: true}, bare))],
             tip: "Seabass may not read SHUT"},
            {tag: "does not answer", sticks: [at("DEAF", Object.assign({unanswered: true}, bare))],
             tip: "DEAF doesn't answer, try again in a moment"},
            {tag: "still being read", sticks: [at("NEW", {readOnlyKnown: false})],
             tip: "NEW is still being read, try again in a moment"},
            {tag: "two", sticks: [at("EMPTY", bare), testCase.readOnlyStick],
             tip: "EMPTY has no library Seabass can export to\nLOCKED is write-protected"},
        ];
    }
    function test_withNoTargetTheEntrySaysWhy(data) {
        const page = makeScanPage([testCase.thisStick].concat(data.sticks));
        const requested = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: page, signalName: "exportPlaylistRequested"});
        const menu = openMenu(page);
        compare(exportTexts(menu), "");
        const item = findChild(page, "exportPlaylistItem");
        compare(item.visible, true);
        compare(item.enabled, false);
        compare(item.ToolTip.text, data.tip);
        // A click on it does nothing: no request.
        mouseClick(item);
        compare(requested.count, 0);
        closeMenu(menu);
    }

    // The greyed entry's tooltip comes up under the pointer, though a
    // disabled item takes no hover, and goes with it.
    function test_theGreyedEntryShowsItsTip() {
        const page = makeScanPage([testCase.thisStick]);
        const menu = openMenu(page);
        const item = findChild(page, "exportPlaylistItem");
        compare(item.ToolTip.visible, false);
        mouseMove(item, item.width / 2, item.height / 2);
        tryCompare(item.ToolTip, "visible", true);
        const other = findChild(page, "importTracksItem");
        mouseMove(other, other.width / 2, other.height / 2);
        tryCompare(item.ToolTip, "visible", false);
        closeMenu(menu);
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
            signal exported(bool whole)
            function prepare(sr, se, tr, te, playlist, id, format) {
                calls = calls.concat([["prepare", sr, se, tr, te, playlist, id, format]]);
            }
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
                sourceFormat: "engine"
                targetLabel: "OTHERSTICK"
                targetLibraryId: "id-other"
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
                                "/nonexistent/OTHERSTICK/PIONEER", "/nonexistent/OTHERSTICK/Engine Library", "Peak", "id-other",
                                "engine"]));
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

    // While both sticks are read the report is in the middle of the window,
    // with a bar, its title and Cancel clear of one another, over the whole
    // page; and it alone says what is going on.
    function test_readingSaysSoInTheMiddle() {
        const made = makeExportPage();
        const page = made.page;
        made.controller.overview = {};
        made.controller.busy = true;
        const column = findChild(page, "busyOverlayColumn");
        verify(column !== null && column.visible);
        verify(waitForPolish(testCase.Window.window));
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/ExportPlaylistPage-reading.png");
        }
        verify(column.width >= 300, "wide enough to read: " + column.width);
        const at = column.mapToItem(null, column.width / 2, column.height / 2);
        const win = testCase.Window.window;
        verify(Math.abs(at.x - win.width / 2) <= 1, "centred across: " + at.x + " of " + win.width);
        verify(Math.abs(at.y - win.height / 2) <= 1, "centred down: " + at.y + " of " + win.height);
        const track = findChild(column, "progressTrack");
        verify(track.width >= 300, "the bar's width: " + track.width);
        const title = findChild(column, "busyOverlayTitle");
        const cancel = findChild(column, "cancelButton");
        compare(title.text, "Reading both sticks...");
        verify(title.width >= title.implicitWidth - 1 || title.lineCount > 1, "the title fits");
        verify(cancel.visible && cancel.width > 0);
        const place = (item) => item.mapToItem(column, 0, 0);
        verify(place(title).y + title.height <= place(track).y, "the title ends over the bar");
        verify(place(track).y + track.height <= place(cancel).y, "Cancel is under the bar");
        compare(findChild(page, "busyOverlayScrim").width, page.width);
        compare(findChild(page, "exportHeadline").text, "\u201cPeak\u201d from TESTSTICK to OTHERSTICK",
                "said once, by the report");
        mouseClick(cancel);
        compare(made.controller.calls[made.controller.calls.length - 1][0], "cancel");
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

    // While a question is open the export button is there, says what it
    // waits for and leads to the question; every question says whether it
    // has its answer, and which.
    function test_theButtonSaysWhatItWaitsFor() {
        const made = makeExportPage();
        const page = made.page;
        const overlay = findChild(page, "saveOverlay");
        const button = findChild(overlay, "saveButton");
        const left = findChild(overlay, "saveBlockedLabel");
        const scroll = findChild(page, "exportScroll");
        compare(overlay.visible, true, "there from the start");
        compare(overlay.canSave, false);
        compare(findChild(overlay, "saveButtonLabel").text, "Export Playlist");
        compare(left.visible, true);
        compare(left.text, "2 questions left");
        compare(findChild(page, "existingAnswer").text, "Not answered yet");
        compare(findChild(page, "differsAnswer").text, "Not answered yet");

        mouseClick(findChild(page, "addMissingButton"));
        compare(findChild(page, "existingAnswer").text, "Chosen: add the missing tracks to it");
        compare(left.text, "1 question left");

        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/export_playlist_question_left.png");
        }

        // A low page: the open question is out of sight, the button leads
        // to it and saves nothing.
        page.StackView.view.height = 360;
        verify(waitForPolish(page.Window.window));
        scroll.contentY = 0;
        const calls = made.controller.calls.length;
        mouseClick(button);
        compare(made.controller.calls.length, calls, "a click answers and saves nothing");
        const keep = findChild(page, "keepTargetButton");
        const y = keep.mapToItem(scroll, 0, 0).y;
        verify(y >= 0 && y + keep.height <= scroll.height, "the question is in view: " + y + " of " + scroll.height);
        tryCompare(keep, "activeFocus", true);

        mouseClick(keep);
        compare(findChild(page, "differsAnswer").text, "Chosen: OTHERSTICK's track");
        compare(left.visible, false);
        compare(overlay.visible, false, "nothing is staged by the stand-in");
    }

    function test_noButtonWhereNothingCanBeExported_data() {
        return [{tag: "refused", change: {refusal: "This stick cannot be written."}}, {tag: "no room", change: {fits: false}}];
    }
    function test_noButtonWhereNothingCanBeExported(data) {
        const made = makeExportPage();
        made.controller.overview = Object.assign({}, made.controller.overview, data.change);
        compare(findChild(made.page, "saveOverlay").visible, false);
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

    // Nothing is written before Export Playlist is pressed (Sebastian, 20
    // Dec): the page says it is ready and waits.
    function test_aNewPlaylistWaitsForSave() {
        const made = makeExportPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        stageNewPlaylist(made.controller);
        wait(20);
        compare(session.saves, 0);
        compare(made.controller.calls.filter(call => call[0] === "dropStaged").length, 0);
        compare(findChild(made.page, "exportState").text,
                "Ready: Export Playlist saves it to OTHERSTICK as “Peak”, with a backup first.");
        // Saved by the person it is done too. Read again, the other stick
        // has the playlist, and the page would ask about the one just made.
        made.controller.overview = Object.assign({}, made.controller.overview, {openQuestions: 1, staged: false});
        made.controller.exported(true);
        compare(findChild(made.page, "exportState").text, "Saved to OTHERSTICK as “Peak”.");
        compare(findChild(made.page, "saveOverlay").visible, false, "no question left after it");
        compare(made.controller.calls.filter(call => call[0] === "refresh").length, 0);
    }

    // Saving shows the progress dialog every save has, in front of the
    // page, and no bar of the page's own.
    function test_savingShowsTheProgressDialog() {
        const made = makeExportPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        const dialog = findChild(made.page, "writeProgressDialog");
        dialog.session = session;
        stageNewPlaylist(made.controller);
        compare(dialog.visible, false, "nothing is saved yet");
        session.writing = true;
        tryCompare(dialog, "opened", true);
        compare(dialog.modal, true);
        compare(findChild(made.page, "exportSaveProgress"), null);
        session.writing = false;
        tryCompare(dialog, "visible", false);
    }

    readonly property string wholeStickRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: realExportComponent
        StackView {
            id: realStack
            property var parameters: ({})
            Component { id: realPage; ExportPlaylistPage {} }
            Component.onCompleted: push(realPage, parameters, StackView.Immediate)
        }
    }

    // Two copies of a whole stick and the page's own controller: an export
    // to a new playlist, every question answered, waits. Not a file of the
    // other stick is written before Export Playlist is pressed, and once
    // it is the playlist is saved.
    function test_nothingIsWrittenBeforeThePress() {
        const a = stickFixture.wholeStickCopy(testCase.wholeStickRoot);
        const b = stickFixture.wholeStickCopy(testCase.wholeStickRoot);
        verify(a.length > 0 && b.length > 0, "the fixture must copy");
        // Reading a stick keeps a cache and a log on it, in Seabass's own
        // folder. Its backups are there too, and those count.
        const libraryFiles = () => stickFixture.filesOf(b).filter(file =>
            !file.startsWith("/Seabass/caches/") && !file.startsWith("/Seabass/seabass.log "));
        const before = libraryFiles();
        verify(before.length > 5, "its files: " + before.length);
        const libraryId = EditSessionRegistry.libraryIdForPath(b + "/PIONEER");
        const stack = createTemporaryObject(realExportComponent, testCase, {width: 1000, height: 800, parameters: {
            sourceLabel: "TESTSTICK", sourceRekordboxPath: a + "/PIONEER", sourceEnginePath: a + "/Engine Library",
            playlist: "probe50", sourceFormat: "rekordbox", targetLabel: "OTHERSTICK",
            targetRekordboxPath: b + "/PIONEER", targetEnginePath: b + "/Engine Library"}});
        const page = stack.currentItem;
        const exporter = page.exporter;
        tryVerify(() => !exporter.busy && page.ready, 120000, "both sticks are read");
        compare(page.overview.refusal, "");
        const session = EditSessionRegistry.sessionFor(libraryId);
        let began = false;
        const look = () => { began = began || session.writing; };
        session.stateChanged.connect(look);
        verify(exporter.setExistingPlaylist("rename", "Friday"));
        tryVerify(() => !exporter.busy && (page.overview.staged === true || began), 120000,
                  "ready: " + JSON.stringify(page.overview.openQuestions) + exporter.errorMessage);
        // Where the page saved by itself before, and some time past it.
        tryVerify(() => session.stickSpaceMeasured || began, 60000, "ready to be saved");
        wait(1500);
        session.stateChanged.disconnect(look);
        compare(began, false, "no save began unasked");
        verify(session.pendingCount > 0, "it waits");
        verify(page.overview.staged, "still staged");
        compare(libraryFiles().filter(file => before.indexOf(file) < 0).join(", "), "", "no file changed or added");
        compare(libraryFiles().length, before.length, "and none gone");
        verify(findChild(page, "exportState").text.startsWith("Ready: Export Playlist saves it to "));

        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        const button = findChild(page, "saveButton");
        verify(button.enabled);
        mouseClick(button);
        tryVerify(() => session.writing || summary !== null, 10000, "the press saves");
        tryVerify(() => summary !== null, 120000, "and the save ends");
        session.saveFinished.disconnect(done);
        compare(summary.error, "");
        // The libraries' files, without Engine's m.db: after a save and
        // after an undo Seabass sets the player's import counter in it.
        const compared = files => files.filter(file => !file.startsWith("/Seabass/")
                                                       && !file.startsWith("/Engine Library/Database2/m.db "));
        for (const name of ["export.pdb", "exportLibrary.db"]) {
            verify(compared(libraryFiles()).some(file => file.startsWith("/PIONEER/rekordbox/" + name + " ")
                                                         && before.indexOf(file) < 0), name + " is written now");
        }
        verify(libraryFiles().some(file => /^\/Seabass\/backups\/.+\/backup\.zip /.test(file)), "with a backup on the stick");
        tryCompare(findChild(page, "exportState"), "text", "Saved to OTHERSTICK as \u201cFriday\u201d.");

        // The backup was made before the first write: undone from it,
        // every file is as it was before the press.
        summary = null;
        session.saveFinished.connect(done);
        verify(session.canUndo);
        session.undoLastSave();
        tryVerify(() => summary !== null, 120000, "the undo ends");
        session.saveFinished.disconnect(done);
        compare(summary.error, "");
        const undone = compared(libraryFiles());
        compare(undone.filter(file => before.indexOf(file) < 0)
                    .concat(compared(before).filter(file => undone.indexOf(file) < 0)).join(", "),
                "", "the backup holds the files from before");
    }

    // Adding to a playlist the other stick has waits for Save.
    function test_addingToAPlaylistWaitsForSave() {
        const made = makeExportPage();
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistExists: true, existingChoice: "add", openQuestions: 0, staged: true});
        compare(findChild(made.page, "exportState").text,
                "Ready: Export Playlist adds the missing tracks to “Peak” on OTHERSTICK, with a backup first.");
        made.controller.exported(true);
        compare(findChild(made.page, "exportState").text, "Saved: the missing tracks are in “Peak” on OTHERSTICK.");
    }

    // Stopped part way, the page reads the sticks again and leaves the
    // rest to Save.
    function test_aStoppedSaveReadsTheSticksAgain() {
        const made = makeExportPage();
        stageNewPlaylist(made.controller);
        const staged = made.controller.overview;
        made.controller.stagedCount = 1;
        made.controller.exported(false);
        compare(made.controller.calls[made.controller.calls.length - 1][0], "refresh");
        made.controller.overview = Object.assign({}, staged);
        verify(findChild(made.page, "exportState").text.startsWith("Ready: "));
    }

    // A staged export of a new playlist, as the controller says it.
    function stageNewPlaylist(controller) {
        controller.overview = Object.assign({}, controller.overview, {
            playlistExists: false, targetPlaylist: "Peak", openQuestions: 0, staged: true});
    }

    // A save that skipped something left nothing waiting, and is still not
    // said to have saved it all.
    function test_aSaveThatSkippedIsNotSaidToBeWhole() {
        const made = makeExportPage();
        stageNewPlaylist(made.controller);
        made.controller.stagedCount = 0;
        made.controller.exported(false);
        verify(!findChild(made.page, "exportState").text.startsWith("Saved to "));
        compare(made.controller.calls[made.controller.calls.length - 1][0], "refresh");
    }

    // Little room on the other stick is said, and holds nothing up.
    function test_littleRoomOnTheOtherStickIsSaid() {
        stickSpaceHooks.setNoRoom(true);
        const made = makePushedPage();
        const dialog = findChild(made.page, "lowSpaceDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Little room on OTHERSTICK");
        dialog.accept();
        tryCompare(dialog, "visible", false);
        tryCompare(made.stack, "busy", false);
        verify(made.stack.currentItem === made.page);
    }

    // What the page reads of the other stick's edit session.
    Component {
        id: fakeSessionComponent
        QtObject {
            property bool writing: false
            property bool writingPassively: false
            property string stickLabel: "OTHERSTICK"
            property string writeLabel: "Backing up"
            property string writeNotice: ""
            property int writeCurrent: 1
            property int writeTotal: 3
            property bool cancelRequested: false
            property bool waitingToPutBack: false
            property bool canUndo: false
            property int undone: 0
            property int saves: 0
            function save() { saves += 1; }
            function saveInBackground() { saves += 1; }
            property string backgroundTag: ""
            signal saveFinished(var summary)
            signal changesDiscarded()
            function undoLastSave() { undone += 1; }
        }
    }

    // The app's window and page stack, with the page on it as Browse
    // pushes it.
    Component {
        id: stackWindowComponent
        Window {
            id: stackWindow
            width: 1000
            height: 800
            visible: true
            property alias stack: pages
            property Component blank: Item {}
            FadeStackView {
                id: pages
                anchors.fill: parent
                initialItem: stackWindow.blank
            }
        }
    }
    Component {
        id: pushedPageComponent
        ExportPlaylistPage {
            sourceLabel: "TESTSTICK"
            sourceRekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            sourceEnginePath: ""
            playlist: "Peak"
            targetLabel: "OTHERSTICK"
            targetLibraryId: "id-other"
            targetRekordboxPath: "/nonexistent/OTHERSTICK/PIONEER"
            targetEnginePath: ""
        }
    }
    function makePushedPage() {
        const win = createTemporaryObject(stackWindowComponent, null);
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        win.stack.push(pushedPageComponent);
        const page = win.stack.push(pushedPageComponent, {controller: controller});
        tryCompare(win.stack, "busy", false);
        compare(page.StackView.status, StackView.Active);
        return {win: win, stack: win.stack, page: page, controller: controller};
    }
    function called(controller, name) {
        return controller.calls.filter(call => call[0] === name).length;
    }

    // Every way off the page while the sticks are still read: the run is
    // cancelled, so nothing is staged behind the page.
    function test_leavingStopsTheReading_data() {
        return [
            {tag: "Back", leave: made => findChild(made.page.header, "backButton").clicked()},
            {tag: "Home", leave: made => findChild(made.page, "exportEditHost").requestLeave(() => made.stack.pop(null))},
            {tag: "stick gone", leave: made => made.stack.pop(null)},
            {tag: "another page instead", leave: made => made.stack.replace(made.win.blank)}];
    }
    function test_leavingStopsTheReading(data) {
        const made = makePushedPage();
        data.leave(made);
        compare(made.page.StackView.status, StackView.Deactivating);
        compare(called(made.controller, "cancel"), 1);
        tryCompare(made.stack, "busy", false);
    }

    // Discarded while a newer answer is prepared: that one is stopped too,
    // and the page does not go on saying "Ready".
    function test_aDiscardStopsThePreparing() {
        const made = makePushedPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistExists: false, targetPlaylist: "Peak", openQuestions: 0, staged: false});
        made.controller.busy = true;
        session.changesDiscarded();
        compare(called(made.controller, "cancel"), 1);
        compare(findChild(made.page, "exportState").text, "Discarded: nothing waits to be saved to OTHERSTICK.");
        // Another answer prepares it anew.
        made.controller.busy = false;
        made.controller.busy = true;
        compare(findChild(made.page, "exportState").text, "Nothing to export.");
    }

    // Held until the next one: without a parent it could be collected
    // before its destroy() runs, and its popups would warn.
    property var openedMain: null
    // The page offers the way back beside "Saved".
    function test_theSaveCanBeUndoneHere() {
        const made = makeExportPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        const undo = findChild(made.page, "undoExportButton");
        compare(undo.visible, false);
        stageNewPlaylist(made.controller);
        session.canUndo = true;
        compare(undo.visible, false, "not before the export is saved");
        made.controller.exported(true);
        compare(undo.visible, true);
        verify(waitForPolish(made.page.Window.window));
        mouseClick(undo);
        compare(session.undone, 1);
        session.saveFinished({undo: true, cancelled: false, error: "The stick went."});
        compare(findChild(made.page, "exportState").text, "Saved to OTHERSTICK as “Peak”.", "an undo that failed");
        session.saveFinished({undo: true, cancelled: false, error: ""});
        compare(findChild(made.page, "exportState").text, "Undone: “Peak” is off OTHERSTICK again.");
        compare(undo.visible, false);
    }

    // Tracks added to a playlist the other stick had, saved by the person:
    // undone, that playlist is still there.
    function test_addedTracksCanBeUndoneHere() {
        const made = makeExportPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistExists: true, existingChoice: "add", openQuestions: 0, staged: true});
        session.canUndo = true;
        made.controller.exported(true);
        compare(findChild(made.page, "undoExportButton").visible, true);
        session.saveFinished({undo: true, cancelled: false, error: ""});
        compare(findChild(made.page, "exportState").text, "Undone: “Peak” on OTHERSTICK is as it was.");
    }

    // Leaving while a changed answer is still worked out: the question's
    // Save waits as the button does, and is not offered once nothing is
    // staged any more.
    function test_leavingWaitsForTheAnswerToo() {
        const made = makeExportPage();
        const dialog = findChild(made.page, "unsavedDialog");
        const save = findChild(dialog.footer, "saveButton");
        const asked = createTemporaryObject(signalSpyComponent, testCase, {target: dialog, signalName: "saveRequested"});
        made.controller.busy = true;
        dialog.open();
        tryCompare(dialog, "opened", true);
        compare(dialog.saveOffered, true);
        compare(save.enabled, false);
        verify(dialog.detailText.indexOf("in a moment") > 0, dialog.detailText);
        mouseClick(save);
        keyClick(Qt.Key_Return);
        compare(asked.count, 0, "neither a click nor Return saves");
        compare(dialog.opened, true);
        made.controller.busy = false;
        compare(save.enabled, true);
        compare(dialog.saveOffered, false, "nothing is staged: Stay or Discard");
        dialog.close();
    }

    // The sticks could not be read for the last answer: the page says that
    // the export still has the ones before it.
    function test_anAnswerThatCouldNotBeReadIsSaid() {
        const made = makeExportPage();
        const kept = findChild(made.page, "exportKeptAnswers");
        made.controller.overview = Object.assign({}, made.controller.overview, {
            playlistExists: true, existingChoice: "add", openQuestions: 0, staged: true});
        compare(kept.visible, false);
        made.controller.busy = true;
        made.controller.errorMessage = "The stick could not be read.";
        compare(kept.visible, false, "not while it reads");
        made.controller.busy = false;
        compare(kept.visible, true);
        // Nothing is staged (a first read that failed): nothing is kept.
        made.controller.overview = Object.assign({}, made.controller.overview, {staged: false});
        compare(kept.visible, false);
    }

    // The window's question about closing waits for a changed answer too.
    function test_closingTheWindowWaitsForTheAnswerToo() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null);
        testCase.openedMain = win;
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const page = findChild(win, "stackView").push("qrc:/qt/qml/SeabassGui/src/gui/qml/ExportPlaylistPage.qml",
            {sourceLabel: "TESTSTICK", sourceRekordboxPath: "/nonexistent/TESTSTICK/PIONEER", sourceEnginePath:
             "/nonexistent/TESTSTICK/Engine Library", playlist: "Peak", targetLabel: "OTHERSTICK",
             targetLibraryId: "id-other", targetRekordboxPath: "/nonexistent/OTHERSTICK/PIONEER",
             targetEnginePath: "/nonexistent/OTHERSTICK/Engine Library"}, StackView.Immediate);
        verify(page !== null);
        page.controller = controller;
        const dialog = findChild(win, "quitDialog");
        controller.busy = true;
        compare(dialog.saveHeld, true);
        dialog.open();
        compare(findChild(dialog.footer, "saveButton").enabled, false);
        controller.busy = false;
        compare(dialog.saveHeld, false);
        compare(dialog.saveOffered, false, "nothing is staged after the wait");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // A save that began while a changed answer was still worked out wrote
    // the answer before it: not done, the sticks are read again.
    function test_aSaveOfTheOldAnswerIsNotTheEnd() {
        const made = makeExportPage();
        const session = createTemporaryObject(fakeSessionComponent, testCase);
        made.page.writeSession = session;
        made.controller.busy = true;
        compare(findChild(made.page, "saveOverlay").held, true, "the button does not save meanwhile");
        session.writing = true;
        made.controller.busy = false;
        session.writing = false;
        made.controller.exported(true);
        verify(!findChild(made.page, "exportState").text.startsWith("Saved"));
        compare(called(made.controller, "refresh"), 1);
    }

    // #616: the answers for a playlist that is there go onto more lines where
    // one has no room for them.
    function test_theAnswersFitTheLeastWidth_data() {
        return NarrowWindow.mainWindows();
    }
    function test_theAnswersFitTheLeastWidth(data) {
        const made = makeExportPage();
        made.controller.setExistingPlaylist("add", "");
        made.controller.setDifferingChoice("/a/Contents/two.mp3", "keep");
        const stack = made.page.StackView.view;
        SystemFontMetrics.generalPointSizeOverride = data.points;
        if (data.points > 0) {
            made.page.font.pointSize = data.points;
        }
        stack.width = data.width;
        waitForRendering(made.page);
        compare(NarrowWindow.settledProblems(testCase, made.page,
                    ["existingTitle", "addMissingButton", "newNameButton", "newNameField", "existingUndoButton",
                     "keepAllButton", "differsSourceSide", "differsTargetSide", "keepTargetButton", "leaveOutButton"],
                    Theme.pageMargin), "");
    }
}
