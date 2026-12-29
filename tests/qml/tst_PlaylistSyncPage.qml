// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb
import "NarrowWindow.js" as NarrowWindow

// Library Health's "Cue Lists" page (#55, #60), driven by a stand-in
// controller.
TestCase {
    id: testCase
    name: "PlaylistSyncPage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    // Only what the page and its frame (HealthCheckPage) read.
    Component {
        id: controllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool stickReadOnly: false
            property string deletingPlaylist: ""
            property bool playlistsChecked: true
            property string playlistsError: ""
            property int playlistDifferenceCount: playlistDifferences.length
            property var playlistDifferences: [{
                name: "Minimal", missingSomewhere: false, staged: "",
                sides: [
                    {format: "rekordbox", library: "rekordbox", hasPlaylist: true, members: 83, lacking: [],
                     extra: [], notInEveryLibrary: 0},
                    {format: "engine", library: "Engine", hasPlaylist: true, members: 144, lacking: ["Consciousness, Anyma"],
                     extra: [], notInEveryLibrary: 68}],
                references: [
                    {format: "rekordbox", library: "rekordbox", adds: 0, removes: 0, swaps: 7, leftOut: 0},
                    {format: "engine", library: "Engine", adds: 0, removes: 0, swaps: 0, leftOut: 7}]
            }, {
                name: "Skywalk", missingSomewhere: true, staged: "",
                sides: [{format: "rekordbox", library: "rekordbox", hasPlaylist: false, members: 0, lacking: [],
                         extra: [], notInEveryLibrary: 0},
                        {format: "engine", library: "Engine", hasPlaylist: true, members: 12, lacking: [], extra: [],
                         notInEveryLibrary: 0}],
                references: [{format: "engine", library: "Engine", adds: 12, removes: 0, swaps: 0, leftOut: 0,
                              creates: ["rekordbox"], createdTracks: 12}]
            }]
            property int danglingPlaylistEntryCount: 8
            property var danglingPlaylists: [{playlist: "Whaleshark Cooldown", entries: 8}]
            property bool danglingFixStaged: false
            property int unresolvedPlaylistEntryCount: 120
            property var unresolvedPlaylists: [{playlist: "50th Opening", entries: 8}, {playlist: "Warmup", entries: 112}]
            property bool unresolvedFixStaged: false
            function repairUnresolvedPlaylistEntries() { unresolvedFixStaged = true; }
            function unstageUnresolvedPlaylistEntries() { unresolvedFixStaged = false; }
            property var calls: []
            function setStaged(name, staged) {
                playlistDifferences = playlistDifferences.map(
                    (d) => d.name === name ? Object.assign({}, d, {staged: staged}) : d);
            }
            function alignPlaylist(name, reference) {
                calls.push("align " + name + " " + reference);
                setStaged(name, reference);
            }
            function deletePlaylistEverywhere(name) {
                calls.push("delete " + name);
                setStaged(name, "delete");
            }
            function unstagePlaylist(name) {
                calls.push("unstage " + name);
                setStaged(name, "");
            }
            function removeDanglingPlaylistEntries() { danglingFixStaged = true; }
            function unstageDanglingPlaylistEntries() { danglingFixStaged = false; }
            property string errorMessage: ""
            property string statusMessage: ""
            property string scanningFormat: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property bool scanCancellable: false
            signal scanCancelled()
            property int scanCalls: 0
            function scan(a, b, c) { scanCalls++; }
            function cancelScan() {}
            function undoLastOperation() {}
        }
    }

    Component {
        id: pageComponent
        PlaylistSyncPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
        }
    }

    function test_differencesAreListedAndAPlaylistFollowsALibrary() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        const summary = findChild(page, "playlistsSummary");
        verify(summary.text.indexOf("2 playlists do not hold the same tracks") === 0, summary.text);
        verify(summary.text.indexOf("\u2014") < 0 && summary.text.indexOf("--") < 0, "no dashes on screen");
        const dangling = findChild(page, "danglingSummary");
        verify(dangling.visible && dangling.text.indexOf("8 Engine playlist entries") === 0, dangling.text);
        verify(dangling.text.indexOf("Whaleshark Cooldown: 8") > 0, dangling.text);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 2);

        // Following rekordbox has work (7 swaps); following Engine has
        // none it could write, so no button for it.
        const follow = findChild(rows.itemAt(0), "match_rekordbox");
        verify(follow !== null && follow.visible, "rekordbox can be followed");
        compare(follow.text, "Follow rekordbox");
        const engineButton = findChild(rows.itemAt(0), "match_engine");
        verify(engineButton === null || !engineButton.visible, "nothing to write by following Engine");
        follow.clicked();
        compare(controller.calls[0], "align Minimal rekordbox");
        waitForRendering(page);
        const note = findChild(rows.itemAt(0), "stagedPlaylistNote");
        verify(note.visible && note.text.indexOf("following rekordbox") >= 0, note.text);
        findChild(rows.itemAt(0), "unstagePlaylistButton").clicked();
        compare(controller.calls[1], "unstage Minimal");

        findChild(page, "removeDanglingButton").clicked();
        compare(controller.danglingFixStaged, true);

        if (screenshotDir) {
            controller.unstageDanglingPlaylistEntries();
            page.width = 900;
            page.height = 700;
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/PlaylistSyncPage.png");
        }
    }

    // A row of two different playlists that only read the same (#324) says
    // so, and what following leaves alone; another row says nothing of it.
    function test_aRowOfDifferentPlaylistsSaysSo() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.playlistDifferences = controller.playlistDifferences.map((d) => d.name !== "Minimal" ? d
            : Object.assign({}, d, {references: d.references.map((r) => Object.assign({}, r,
                {leavesAlone: r.format === "rekordbox" ? ["Engine"] : ["rekordbox"]}))}));
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 2);
        const note = findChild(rows.itemAt(0), "anotherPlaylistNote");
        verify(note !== null && note.visible, "the row says the two are different playlists");
        verify(note.text.indexOf("These are different playlists") === 0, note.text);
        verify(note.text.indexOf("\u2014") < 0 && note.text.indexOf("--") < 0, "no dashes on screen");
        verify(!findChild(rows.itemAt(1), "anotherPlaylistNote").visible, "a row of one playlist does not");
        const tip = page.referenceTip(controller.playlistDifferences[0].references[0]);
        verify(tip.indexOf("Engine stays as it is: another playlist there.") >= 0, tip);
    }

    // A conflict (#411) says why and what to do, and offers nothing to
    // press; the other rows are as they were.
    function test_aConflictSaysWhyAndOffersNothing() {
        const why = "In rekordbox the folder \"Crate\" holds \"Mine\". Then check the library again.";
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.playlistDifferences = [{name: "Crate", missingSomewhere: false, staged: "", conflict: why, sides: [],
                                           references: []}].concat(controller.playlistDifferences);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        verify(findChild(page, "playlistsSummary").text.indexOf("3 playlists do not") === 0, "it is counted");
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 3);
        const conflict = findChild(rows.itemAt(0), "playlistConflict");
        verify(conflict !== null && conflict.visible, "the conflict shows");
        compare(conflict.text, "Conflict: " + why);
        verify(conflict.height > 0 && conflict.width <= rows.itemAt(0).width, "inside its row");
        for (const name of ["match_rekordbox", "match_engine", "deletePlaylistButton", "unstagePlaylistButton",
                            "stagedPlaylistNote", "anotherPlaylistNote"]) {
            const item = findChild(rows.itemAt(0), name);
            verify(item === null || !item.visible, name + " does not show on a conflict");
        }
        verify(!findChild(rows.itemAt(1), "playlistConflict").visible, "another row has none");
        verify(findChild(rows.itemAt(1), "deletePlaylistButton").visible, "and keeps its buttons");
        // Nothing but a conflict: nothing to pick.
        const summary = findChild(page, "playlistsSummary");
        verify(summary.text.indexOf("Pick which library") > 0, summary.text);
        controller.playlistDifferences = [controller.playlistDifferences[0]];
        verify(summary.text.indexOf("Pick which library") < 0, summary.text);
        verify(summary.text.indexOf("each says why, and what you can do.") > 0, summary.text);
    }

    // With both files on the stick nothing is missing: the way out is to
    // give one of them another name, step by step.
    function test_aTrackWithBothFilesThereSaysTheSteps() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const differs = controller.playlistDifferences[0];
        controller.playlistDifferences = [Object.assign({}, differs, {unsureTracks: 1, twoFiles: 1}),
            Object.assign({}, differs, {name: "Peak", unsureTracks: 3, twoFiles: 2})];
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const rows = findChild(page, "playlistDifferences");
        const one = findChild(rows.itemAt(0), "unsureTracksNote");
        verify(one.visible, "the note shows");
        compare(one.text, "1 track stays as it is: two files on the stick have almost the same name, and Seabass cannot tell "
                + "which one it means.\n1. Rename or remove one of them " + (Qt.platform.os === "osx" ? "on a Windows or Linux computer" : "on your computer") + ".\n"
                + "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                + "3. Then follow the library again.");
        const some = findChild(rows.itemAt(1), "unsureTracksNote").text;
        compare(some.indexOf("1 track stays as it is: the stick may have more than one file of this name"), 0, some);
        verify(some.indexOf("\n2 tracks stay as they are: for each, two files") > 0, some);
        verify(some.indexOf("\u2014") < 0 && some.indexOf("--") < 0, "no dashes on screen");
    }

    // Tracks whose file cannot be told from another stay as they are (#475):
    // the row says so, and where that is all, nothing is there to pick.
    function test_aTrackThatCannotBeToldStaysAndSaysWhy() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.playlistDifferences = [Object.assign({}, controller.playlistDifferences[0], {unsureTracks: 1}),
            {name: "Peak", missingSomewhere: false, staged: "", unsureTracks: 2, sides: [],
             references: [{format: "rekordbox", library: "rekordbox", adds: 0, removes: 0, swaps: 0, leftOut: 0}]},
            controller.playlistDifferences[1]];
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 3);
        const one = findChild(rows.itemAt(0), "unsureTracksNote");
        verify(one !== null && one.visible, "the note shows");
        compare(one.text.indexOf("1 track stays as it is: the stick may have more than one file of this name"), 0, one.text);
        verify(one.text.indexOf("\u2014") < 0 && one.text.indexOf("--") < 0, "no dashes on screen");
        verify(findChild(rows.itemAt(0), "match_rekordbox").visible, "the rest can still be followed");
        compare(findChild(rows.itemAt(1), "unsureTracksNote").text.indexOf("2 tracks stay as they are: "), 0);
        verify(!findChild(rows.itemAt(1), "match_rekordbox").visible, "nothing to follow");
        verify(!findChild(rows.itemAt(2), "unsureTracksNote").visible, "another row has no note");
        const summary = findChild(page, "playlistsSummary");
        verify(summary.text.indexOf("Pick which library") > 0, summary.text);
        controller.playlistDifferences = [controller.playlistDifferences[1]];
        verify(summary.text.indexOf("Pick which library") < 0, summary.text);
        verify(summary.text.indexOf("each says why, and what you can do.") > 0, summary.text);
    }

    // One playlist in different folders (#421): where each library has it,
    // one button per place, nothing chosen beforehand.
    function test_aMovedPlaylistSaysWhereItIs() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.playlistDifferences = [{name: "Crate", missingSomewhere: false, staged: "", conflict: "", sides: [], references: [],
            tracksDiffer: false,
            places: [{format: "engine", libraries: ["Engine DJ"], titles: ["Crate"], folder: "", moves: ["OneLibrary", "rekordbox"]},
                     {format: "onelibrary", libraries: ["OneLibrary", "rekordbox"], titles: ["A", "Crate"], folder: "A",
                      moves: ["Engine DJ"]}]}].concat(controller.playlistDifferences);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        verify(findChild(page, "playlistsSummary").text.indexOf("3 playlists do not match in every library") === 0);
        const rows = findChild(page, "playlistDifferences");
        const row = rows.itemAt(0);
        const texts = [];
        const collect = (item) => {
            if (item.visible && typeof item.text === "string") {
                texts.push(item.text);
            }
            for (const child of item.children) {
                collect(child);
            }
        };
        collect(row);
        const all = texts.join("\n");
        verify(findChild(row, "playlistMoved").visible && all.indexOf("Moved: ") >= 0, all);
        verify(all.indexOf("Engine DJ: at the top level") >= 0, all);
        verify(all.indexOf("OneLibrary and rekordbox: in the folder \"A\"") >= 0, all);
        verify(all.indexOf("missing") < 0 && all.indexOf("staged") < 0, all);
        verify(all.indexOf("\u2014") < 0 && all.indexOf("--") < 0, "no dashes on screen");
        verify(!findChild(row, "deletePlaylistButton").visible, "no delete");
        const top = findChild(row, "place_engine");
        const inA = findChild(row, "place_onelibrary");
        compare(top.text, "Move to the Top Level");
        compare(inA.text, "Move to \"A\"");
        compare(inA.tip, "Moves it in Engine DJ, with everything inside it, where OneLibrary and rekordbox have it.");
        inA.clicked();
        compare(controller.calls[0], "align Crate onelibrary");
        waitForRendering(page);
        const note = findChild(rows.itemAt(0), "stagedPlaylistNote");
        compare(note.text, "staged: moving it where OneLibrary and rekordbox have it, not saved yet");
        verify(!findChild(rows.itemAt(0), "place_engine").visible, "no other choice while staged");
        verify(!findChild(rows.itemAt(1), "playlistMoved").visible, "another row says nothing of it");
        verify(findChild(rows.itemAt(1), "deletePlaylistButton").visible, "and keeps its buttons");
    }

    // Another playlist of Engine's where the folder of a conflict is now
    // (#411): it says to settle that one first. Nothing to follow; it can
    // still be deleted.
    function test_aRowHeldByAConflictCannotBeFollowed() {
        const why = "Seabass cannot make the libraries match here yet: the conflict for \"Crate\" is about the folder too.";
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const follows = (row) => controller.playlistDifferences[0].references
            .map((r) => findChild(row, "match_" + r.format)).filter((b) => b !== null && b.visible).length;
        const rows = findChild(page, "playlistDifferences");
        verify(follows(rows.itemAt(0)) > 0, "it can be followed");
        verify(!findChild(rows.itemAt(0), "playlistHeldBy").visible, "and says nothing");
        controller.playlistDifferences = [Object.assign({}, controller.playlistDifferences[0], {heldBy: why})]
            .concat(controller.playlistDifferences.slice(1));
        waitForRendering(page);
        const held = findChild(rows.itemAt(0), "playlistHeldBy");
        verify(held.visible && held.height > 0 && held.width <= rows.itemAt(0).width, "inside its row");
        compare(held.text, why);
        compare(follows(rows.itemAt(0)), 0, "nothing to follow");
        verify(findChild(rows.itemAt(0), "deletePlaylistButton").visible, "it can be deleted");
        verify(!findChild(rows.itemAt(1), "playlistHeldBy").visible, "the other row is as it was");
    }

    // Following Engine for a playlist that holds playlists there fills a
    // folder's "<name> tracks" on the Pioneer side: said before Save (#361).
    function test_theTipSaysWhereATracksPlaylistIsMade() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const reference = {format: "engine", library: "Engine", adds: 2, removes: 0, swaps: 0, leftOut: 0,
                           creates: ["rekordbox", "OneLibrary"], createdTracks: 2,
                           tracksChildIn: ["rekordbox", "OneLibrary"], tracksChildName: "Crate tracks"};
        const tip = page.referenceTip(reference);
        verify(tip.indexOf("In rekordbox and OneLibrary a playlist holds tracks or other playlists, not both, so the "
                           + "tracks go into the playlist \"Crate tracks\", first in the folder, made with the "
                           + "folder where missing.") >= 0, tip);
        verify(tip.indexOf("\u2014") < 0 && tip.indexOf("--") < 0, "no dashes on screen");
        const plain = page.referenceTip(Object.assign({}, reference, {tracksChildIn: []}));
        verify(plain.indexOf("Crate tracks") < 0, plain);
    }

    // A playlist only Engine has: following Engine creates it in rekordbox
    // (the tooltip says so), and Delete Playlist, on every row, stages
    // deleting it from the libraries that have it, with a note and Unstage.
    // The note that Seabass could not create it is gone (Sebastian
    // 2026-10-17).
    function test_aPlaylistMissingSomewhereIsCreatedOrDeleted() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 2);
        const skywalk = rows.itemAt(1);
        const follow = findChild(skywalk, "match_engine");
        verify(follow !== null && follow.visible, "Engine can be followed");
        verify(follow.tip.indexOf("Creates it in rekordbox with 12 tracks.") === 0, follow.tip);
        const remove = findChild(skywalk, "deletePlaylistButton");
        verify(remove !== null && remove.visible && remove.enabled, "Delete Playlist on a row missing somewhere");
        compare(remove.text, "Delete Playlist");
        compare(remove.tip, "Deletes \"Skywalk\" from Engine. Tracks stay.");
        const other = findChild(rows.itemAt(0), "deletePlaylistButton");
        verify(other !== null && other.visible, "and on a row every library has");
        compare(other.tip, "Deletes \"Minimal\" from rekordbox and Engine. Tracks stay.");

        const sayings = [];
        const collect = (item) => {
            if (item.text !== undefined && typeof item.text === "string") {
                sayings.push(item.text);
            }
            for (let i = 0; i < item.children.length; ++i) {
                collect(item.children[i]);
            }
        };
        collect(page);
        verify(sayings.length > 0);
        verify(sayings.every((t) => t.indexOf("cannot create a playlist") < 0), "the old note is gone");
        const summary = findChild(page, "playlistsSummary");
        verify(summary.text.indexOf("A playlist only some libraries have can be created in the others from the one "
                                    + "that has it, or deleted everywhere.") > 0, summary.text);

        // The model is replaced on every staging, so the row's items are
        // looked up again each time.
        const inSkywalk = (name) => findChild(rows.itemAt(1), name);
        const last = () => controller.calls[controller.calls.length - 1];
        remove.clicked();
        compare(last(), "delete Skywalk");
        waitForRendering(page);
        verify(inSkywalk("stagedPlaylistNote").visible, "staged");
        compare(inSkywalk("stagedPlaylistNote").text, "staged: deleting from Engine, not saved yet");
        verify(!inSkywalk("deletePlaylistButton").visible && !inSkywalk("match_engine").visible, "one resolution at a time");
        verify(inSkywalk("unstagePlaylistButton").visible);
        inSkywalk("unstagePlaylistButton").clicked();
        compare(last(), "unstage Skywalk");
        waitForRendering(page);
        verify(!inSkywalk("stagedPlaylistNote").visible && inSkywalk("deletePlaylistButton").visible
               && inSkywalk("match_engine").visible, "unstaged");

        inSkywalk("match_engine").clicked();
        compare(last(), "align Skywalk engine");
        waitForRendering(page);
        compare(inSkywalk("stagedPlaylistNote").text, "staged: following Engine, not saved yet");
        controller.writing = true;
        controller.setStaged("Skywalk", "");
        waitForRendering(page);
        verify(!inSkywalk("deletePlaylistButton").enabled && !inSkywalk("match_engine").enabled, "not while writing");
    }

    // While a Delete Playlist reads the stick, its row says so and no
    // row's Delete Playlist can be pressed.
    function test_aDeleteBeingLookedUpShowsAndBlocksTheOthers() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 2);
        const button = (row) => findChild(rows.itemAt(row), "deletePlaylistButton");
        verify(button(0).enabled && button(1).enabled);
        controller.deletingPlaylist = "Skywalk";
        waitForRendering(page);
        compare(button(1).text, "Reading the stick", "the row being read says so");
        compare(button(0).text, "Delete Playlist");
        verify(!button(0).enabled && !button(1).enabled, "no second delete while it reads");
        controller.deletingPlaylist = "";
        waitForRendering(page);
        verify(button(0).enabled && button(1).enabled);
        compare(button(1).text, "Delete Playlist");
    }

    // Entries the player cannot see: said with their playlists, and the
    // button stages the repair and takes it back.
    // Forty playlists do not fit the page: the list scrolls, with room under
    // the last row for the floating Save button, and the last row can be
    // brought on screen.
    function test_aLongListOfPlaylistsScrolls() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        const one = controller.playlistDifferences[0];
        const many = [];
        for (let i = 0; i < 40; ++i) {
            const copy = JSON.parse(JSON.stringify(one));
            copy.name = "Playlist " + i;
            many.push(copy);
        }
        controller.playlistDifferences = many;
        const view = findChild(page, "playlistDifferencesView");
        verify(view !== null, "the list is a view");
        tryVerify(() => view.contentHeight > view.height, 5000, "more than fits");
        verify(view.interactive, "and so it scrolls");
        verify(view.bottomMargin >= page.saveClearance - 0.5, "room for the Save button under the last row");
        view.contentY = view.contentHeight + view.bottomMargin - view.height;
        const rows = findChild(page, "playlistDifferences");
        const last = rows.itemAt(39);
        verify(last !== null);
        const bottom = last.mapToItem(view, 0, last.height).y;
        verify(bottom <= view.height + 0.5 && bottom > 0, "the last row is on screen at the end: " + bottom);
    }

    function test_entriesThePlayerCannotSeeAreListedAndRepaired() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        const summary = findChild(page, "unresolvedSummary");
        verify(summary.visible, "shown");
        verify(summary.text.indexOf("120 Engine playlist entries the player cannot see") === 0, summary.text);
        verify(summary.text.indexOf("50th Opening: 8, Warmup: 112") > 0, summary.text);
        verify(summary.text.indexOf("\u2014") < 0 && summary.text.indexOf("--") < 0, "no dashes on screen");
        const button = findChild(page, "repairUnresolvedButton");
        compare(button.text, "Repair Them");
        button.clicked();
        compare(controller.unresolvedFixStaged, true);
        compare(button.text, "Unstage");
        button.clicked();
        compare(controller.unresolvedFixStaged, false);
        controller.unresolvedPlaylistEntryCount = 0;
        verify(!summary.visible, "none: nothing said");
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // #616: a row's answers go onto more lines where one has no room for them.
    function test_theAnswersFitTheLeastWidth_data() {
        return NarrowWindow.mainWindows();
    }
    function test_theAnswersFitTheLeastWidth(data) {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const libraries = ["rekordbox", "OneLibrary", "Engine DJ"];
        const row = {name: "Minimal", missingSomewhere: false, staged: "", conflict: "",
                     sides: libraries.map((name) => ({format: name.toLowerCase(), library: name, hasPlaylist: true, members: 83,
                                                      lacking: [], extra: [], notInEveryLibrary: 0})),
                     references: libraries.map((name) => ({format: name.toLowerCase(), library: name, adds: 1, removes: 0,
                                                           swaps: 0, leftOut: 0}))};
        const moved = {name: "Crate", missingSomewhere: false, conflict: "", sides: [], references: [], tracksDiffer: false,
                       staged: "engine",
                       places: [{format: "engine", libraries: libraries, titles: ["Crate"], moves: ["OneLibrary", "rekordbox"],
                                 folder: ""},
                                {format: "onelibrary", libraries: ["OneLibrary"], titles: ["A", "Crate"], moves: ["Engine DJ"],
                                 folder: "A folder with a name of some length, as DJs have them"}]};
        const open = Object.assign({}, moved, {name: "Other", staged: ""});
        controller.playlistDifferences = [row, moved, open];
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        NarrowWindow.show(testCase, page, SystemFontMetrics, data);
        const rows = findChild(page, "playlistDifferences");
        compare(rows.count, 3);
        const shown = [["match_rekordbox", "match_onelibrary", "match_engine dj", "deletePlaylistButton"],
                       ["stagedPlaylistNote", "unstagePlaylistButton"], ["place_engine", "place_onelibrary"]];
        for (let i = 0; i < shown.length; ++i) {
            compare(NarrowWindow.settledProblems(testCase, rows.itemAt(i), shown[i], 0), "", "row " + i);
        }
    }
}
