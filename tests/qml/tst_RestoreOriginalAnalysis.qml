// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse's Restore original analysis: the playlist menu's item and the
// dialog that follows, with a QtObject standing in for
// OriginalAnalysisController (same properties, signal and calls). What is
// restored and refused is original_analysis_restore_test's and
// kept_analysis_rules_test's to prove; this is what the menu and the
// dialog show and ask.
TestCase {
    id: testCase
    name: "RestoreOriginalAnalysis"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: fakeControllerComponent
        QtObject {
            id: fake
            property var calls: []
            property bool busy: false
            property string keptCountPlaylist: ""
            property int keptCount: -1
            property var lastRestore: ({})
            property var cueReview: []
            // What cachedKeptCount() answers: -1 for nothing known.
            property int cachedCount: -1
            // What cachedKeptWhose() answers for "Warm Up".
            property string cachedWhose: ""
            // What keptOriginalOf() answers, by file.
            property var keptOf: ({})
            signal restoreReady()
            signal restoreRefused(string message)

            function cachedKeptCount(rekordbox, engine, playlist) {
                return playlist === "Warm Up" ? fake.cachedCount : -1;
            }
            function cachedKeptWhose(rekordbox, engine, playlist) {
                fake.calls.push("whose:" + playlist);
                return playlist === "Warm Up" ? fake.cachedWhose : "";
            }
            function keptOriginalOf(rekordbox, engine, file) {
                fake.calls.push("keptOf:" + file);
                return fake.keptOf[file] ?? "";
            }
            function restoreOriginalAnalysisOfTrack(rekordbox, engine, file) {
                fake.calls.push("restoreTrack:" + file);
                return true;
            }
            function refreshKeptCount(rekordbox, engine, playlist) { fake.calls.push("count:" + playlist); }
            function restoreOriginalAnalysis(rekordbox, engine, playlist) {
                fake.calls.push("restore:" + playlist);
                return true;
            }
            // As the controller does: every choice makes a new list.
            property bool followsChoices: false
            function choose(chosen, move) {
                if (fake.followsChoices) {
                    fake.cueReview = fake.cueReview.map(
                        track => chosen(track) ? Object.assign({}, track, {moveCues: move}) : track);
                }
            }
            function setMoveCuesBack(changeId, move) {
                fake.calls.push("move:" + changeId + ":" + move);
                fake.choose(track => track.changeId === changeId, move);
                return true;
            }
            function setMoveCuesBackForAll(move) {
                fake.calls.push("all:" + move);
                fake.choose(() => true, move);
                return true;
            }
            function dropStaged() { fake.calls.push("drop"); }
            property var gridOverCuesReview: []
            function setRestoreGridAnyway(changeId, anyway) {
                fake.calls.push("anyway:" + changeId + ":" + anyway);
                fake.gridOverCuesReview = fake.gridOverCuesReview.map(
                    track => track.changeId === changeId ? Object.assign({}, track, {anyway: anyway}) : track);
                return true;
            }
        }
    }

    Component {
        id: menuComponent
        Menu {
            id: menu
            property alias item: restoreItem
            required property var controller
            // The playlist menu's other items, always there.
            MenuItem { text: "Rename" }
            RestoreOriginalAnalysisMenuItem {
                id: restoreItem
                controller: menu.controller
                rekordboxPath: "/stick/PIONEER"
                enginePath: "/stick/Engine Library"
                playlist: "Warm Up"
            }
        }
    }

    Component {
        id: trackMenuComponent
        Menu {
            id: trackMenu
            property alias item: trackItem
            required property var controller
            property bool experimental: true
            property string filePath: "/stick/Contents/one.wav"
            MenuItem { text: "Find matching tracks" }
            RestoreTrackAnalysisMenuItem {
                id: trackItem
                controller: trackMenu.controller
                rekordboxPath: "/stick/PIONEER"
                enginePath: "/stick/Engine Library"
                filePath: trackMenu.filePath
                experimental: trackMenu.experimental
            }
        }
    }

    Component {
        id: dialogComponent
        Item {
            id: host
            width: 900
            height: 700
            property alias dialog: restoreDialog
            required property var controller
            RestoreOriginalAnalysisDialog {
                id: restoreDialog
                controller: host.controller
            }
        }
    }

    function calledWith(fake, call) {
        return fake.calls.indexOf(call) >= 0;
    }

    function countCalls(fake) {
        return fake.calls.filter(call => call.startsWith("count:")).length;
    }

    function test_menuItem() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const menu = createTemporaryObject(menuComponent, testCase, {controller: fake});
        verify(menu !== null);
        const item = menu.item;
        compare(countCalls(fake), 0, "nothing asked before the menu opens");
        compare(item.visible, false, "absent before the menu opens");
        compare(item.enabled, false, "and not reachable by the keyboard");

        // Opened with no answer known: asked once, absent for this opening,
        // and an answer that lands while it is open changes nothing.
        menu.open();
        tryCompare(menu, "opened", true);
        compare(countCalls(fake), 1, "asked once for this opening");
        verify(calledWith(fake, "count:Warm Up"));
        compare(item.visible, false, "absent while no answer is known");
        compare(item.enabled, false, "not reachable while absent");
        const heightBefore = menu.height;
        fake.cachedCount = 2;
        fake.keptCountPlaylist = "Warm Up";
        fake.keptCount = 2;
        wait(50);
        compare(item.visible, false, "an answer landing while open does not show it");
        compare(menu.height, heightBefore, "the open menu keeps its height");
        menu.close();
        tryCompare(menu, "visible", false);

        // The next opening goes by the answer at once.
        menu.open();
        tryCompare(menu, "opened", true);
        compare(countCalls(fake), 2, "asked once again for the second opening");
        compare(item.visible, true, "shown the moment the menu opens, the answer cached");
        compare(item.enabled, true);
        compare(item.text, "Restore original analysis (2 tracks)", "the count in the item");
        fake.busy = true;
        compare(item.enabled, false, "disabled while the controller is busy");
        fake.busy = false;
        item.triggered();
        verify(calledWith(fake, "restore:Warm Up"), "triggered, the restore of the playlist starts");
        menu.close();
        tryCompare(menu, "visible", false);

        // Nothing kept any more, or another playlist: absent.
        fake.cachedCount = 0;
        menu.open();
        tryCompare(menu, "opened", true);
        compare(item.visible, false, "absent with nothing kept");
        menu.close();
        tryCompare(menu, "visible", false);
        fake.cachedCount = 3;
        item.playlist = "Peak Time";
        compare(countCalls(fake), 3, "a playlist changed is not asked about until the menu opens");
        menu.open();
        tryCompare(menu, "opened", true);
        verify(calledWith(fake, "count:Peak Time"));
        compare(item.visible, false, "another playlist's answer does not show it");
        menu.close();
    }

    // With Experimental on the playlist's item says whose originals it
    // gives back: rekordbox's where none has the player's kept with it,
    // plainly the original analysis where some or all have. Off, it reads
    // as it always did, and is there all the same: the way back.
    function test_menuItemSaysWhose() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const menu = createTemporaryObject(menuComponent, testCase, {controller: fake});
        const item = menu.item;
        fake.cachedCount = 2;
        const textWhen = (experimental, whose) => {
            item.experimental = experimental;
            fake.cachedWhose = whose;
            menu.open();
            tryCompare(menu, "opened", true);
            const shown = item.visible;
            const text = item.text;
            menu.close();
            tryCompare(menu, "visible", false);
            verify(shown, "shown with something kept");
            return text;
        };
        compare(textWhen(true, "rekordbox"), "Restore original rekordbox analysis (2 tracks)", "rekordbox's alone");
        compare(textWhen(true, ""), "Restore original analysis (2 tracks)", "some with the player's");
        fake.calls = [];
        compare(textWhen(false, "rekordbox"), "Restore original analysis (2 tracks)", "Experimental off: as always");
        verify(!fake.calls.some(call => call.startsWith("whose:")), "not even asked: " + fake.calls.join(","));
    }

    // A track row's item: named by whose original is kept, absent where
    // nothing is or nothing is known, and only with Experimental on.
    // Triggered, that one track's restore starts.
    function test_trackMenuItem() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const menu = createTemporaryObject(trackMenuComponent, testCase, {controller: fake});
        const item = menu.item;
        const openedWith = (file, whose) => {
            menu.filePath = file;
            const kept = {};
            kept[file] = whose;
            fake.keptOf = kept;
            menu.open();
            tryCompare(menu, "opened", true);
            const state = {visible: item.visible, enabled: item.enabled, text: item.text};
            return state;
        };
        const closed = () => {
            menu.close();
            tryCompare(menu, "visible", false);
        };
        compare(item.visible, false, "absent before the menu opens");

        let state = openedWith("/stick/Contents/one.wav", "rekordbox");
        compare(state.visible, true, "rekordbox's kept: shown");
        compare(state.enabled, true);
        compare(state.text, "Restore original rekordbox analysis");
        verify(calledWith(fake, "keptOf:/stick/Contents/one.wav"), "asked about this track when the menu opened");
        fake.busy = true;
        compare(item.enabled, false, "disabled while the controller is busy");
        fake.busy = false;
        item.triggered();
        verify(calledWith(fake, "restoreTrack:/stick/Contents/one.wav"), "the track's restore starts: " + fake.calls.join(","));
        closed();

        state = openedWith("/stick/Contents/two.wav", "both");
        compare(state.visible, true, "both libraries' kept: shown");
        compare(state.text, "Restore original analysis", "plainly, as both go back");
        closed();

        state = openedWith("/stick/Contents/three.wav", "");
        compare(state.visible, false, "nothing kept: absent");
        compare(state.enabled, false, "and not reachable by the keyboard");
        closed();

        // Experimental off: absent, and the controller not even asked.
        menu.experimental = false;
        fake.calls = [];
        state = openedWith("/stick/Contents/one.wav", "rekordbox");
        compare(state.visible, false, "absent with Experimental off");
        verify(!fake.calls.some(call => call.startsWith("keptOf:")), fake.calls.join(","));
        closed();
    }

    // A refusal opens the dialog saying why, with nothing of an outcome;
    // a restore after it shows its outcome again.
    function test_dialogShowsARefusal() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 2, tracks: 2, leftAlone: [{name: "x.wav", why: "old"}]};
        fake.cueReview = [{changeId: "restore:one", subject: "One", moves: 1, largestMoveMs: 5, moveCues: false}];
        fake.restoreRefused("This track has no original analysis that Analyse again kept.");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "This track has no original analysis that Analyse again kept.");
        compare(dialog.severity, SeabassDialog.Warning);
        compare(dialog.detailText, "", "nothing of an earlier outcome");
        compare(findChild(dialog, "restoreLeftAloneLabel").visible, false);
        compare(findChild(dialog, "restoreCueTracks").visible, false);
        compare(findChild(dialog, "restoreTakeBackButton").visible, false);
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
        fake.lastRestore = {playlist: "", track: "one.wav", staged: 1, tracks: 1, leftAlone: []};
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "\"one.wav\" will get back the analysis rekordbox or the player made.",
                "one track's restore names it");
        verify(dialog.detailText.startsWith("Its beat grid, waveforms and tempo go back to what they were before Seabass "
                                            + "analysed it again."), dialog.detailText);
    }

    // A restore of tracks whose restore waits already: they stay as they
    // were staged, the dialog says so, and Take back is only for what it
    // staged itself.
    function test_dialogSaysWhatWaitsAlready() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "", track: "one.wav", staged: 0, alreadyStaged: 1, tracks: 1, leftAlone: []};
        fake.cueReview = [];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "The original analysis of \"one.wav\" already waits to be saved.");
        compare(dialog.detailText, "To restore it another way, discard the staged changes with Cancel beside Save, then "
                                   + "restore again. Cancel takes back every staged change.", "and how to restore it otherwise");
        compare(dialog.severity, SeabassDialog.Info);
        compare(findChild(dialog, "restoreTakeBackButton").visible, false, "nothing of this restore's to take back");
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
        fake.lastRestore = {playlist: "Warm Up", track: "", staged: 0, alreadyStaged: 2, tracks: 2, leftAlone: []};
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "The original analysis of 2 tracks of \"Warm Up\" already waits to be saved.");
        verify(dialog.detailText.startsWith("To restore them another way"), dialog.detailText);
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
        fake.lastRestore = {playlist: "Warm Up", track: "", staged: 1, alreadyStaged: 1, tracks: 2, leftAlone: []};
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("1 track already waits to be saved and stays as it is. To restore it "
                                         + "another way, discard the staged changes with Cancel beside Save") >= 0,
               dialog.detailText);
        const takeBack = findChild(dialog, "restoreTakeBackButton");
        compare(takeBack.text, "Discard restore", "says what it drops");
        compare(takeBack.visible, true, "Take back for the one this restore staged");
        // The plural forms.
        fake.lastRestore = {playlist: "Warm Up", track: "", staged: 1, alreadyStaged: 3, tracks: 4, leftAlone: []};
        verify(dialog.detailText.indexOf("3 tracks already wait to be saved and stay as they are. To restore them "
                                         + "another way") >= 0, dialog.detailText);
        fake.lastRestore = {playlist: "Warm Up", track: "", staged: 0, alreadyStaged: 1, tracks: 1, leftAlone: []};
        compare(dialog.headline, "The original analysis of 1 track of \"Warm Up\" already waits to be saved.");
        fake.lastRestore = {playlist: "Warm Up", track: "", staged: 1, alreadyStaged: 1, tracks: 2, leftAlone: []};
        mouseClick(takeBack);
        verify(calledWith(fake, "drop"));
    }

    // One track's restore that stages nothing names the track.
    function test_dialogTrackNothingStaged() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "", track: "one.wav", staged: 0, tracks: 1,
                            leftAlone: [{name: "one.wav", why: "Analyse again of it waits to be saved: save it or "
                                                               + "take it back first"}],
                            cueTracks: 0, cuesToMove: 0, autoCueTracks: 0, askedCueTracks: 0,
                            cueFollowThresholdMs: 20};
        fake.cueReview = [];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "\"one.wav\" cannot get its original analysis back.");
        verify(findChild(dialog, "restoreLeftAloneLabel").text.indexOf("waits to be saved") >= 0);
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
    }

    function test_dialogStaged() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 2, tracks: 3,
                            leftAlone: [{name: "gone.wav", why: "its audio file is not on the stick"}],
                            cueTracks: 1, cuesToMove: 2, autoCueTracks: 0, askedCueTracks: 1,
                            cueFollowThresholdMs: 20, blockedCueTracks: 1, unknownOriginTracks: 1};
        fake.cueReview = [{changeId: "restore:one", subject: "One, Artist", moves: 2, largestMoveMs: 31,
                           moveCues: false, chosen: false}];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("2 tracks will get back the analysis") >= 0, dialog.headline);
        verify(dialog.detailText.indexOf("On 1 track cue points sit on a beat") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("On 1 track a cue point stays where it is: another cue point is already "
                                         + "at the place it would go back to.") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("On 1 track what goes back is the analysis that was on the stick before "
                                         + "Seabass analysed it again") >= 0, dialog.detailText);
        const leftLabel = findChild(dialog, "restoreLeftAloneLabel");
        verify(leftLabel.visible && leftLabel.text.indexOf("gone.wav: its audio file is not on the stick") >= 0,
               leftLabel.text);

        // The cue switches: one track's, and all of them.
        const list = findChild(dialog, "restoreCueTracks");
        verify(list.visible, "the tracks whose cue points moved are listed");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "a row per track whose cue points moved");
        compare(list.count, 1);
        const cueSwitch = findChild(list.itemAtIndex(0), "restoreCueSwitch");
        verify(cueSwitch !== null, "a switch per track whose cue points moved");
        tryVerify(() => cueSwitch.width > 0 && cueSwitch.height > 0, 2000, "the switch is shown");
        compare(cueSwitch.checked, false, "off as the review set it");
        mouseClick(cueSwitch);
        verify(calledWith(fake, "move:restore:one:true"), fake.calls.join(","));
        mouseClick(findChild(dialog, "restoreCuesAllOn"));
        verify(calledWith(fake, "all:true"));
        mouseClick(findChild(dialog, "restoreCuesAllOff"));
        verify(calledWith(fake, "all:false"));

        // Take back drops what was staged and closes.
        const takeBack = findChild(dialog, "restoreTakeBackButton");
        verify(takeBack.visible, "Take back is offered while something is staged");
        mouseClick(takeBack);
        verify(calledWith(fake, "drop"));
        tryCompare(dialog, "opened", false);
    }

    // A track whose cue points cannot go back: its switch off and
    // disabled, the reason under it, and a line above saying what the save
    // then does.
    function test_dialogCuesCannotMove() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 2, tracks: 2, leftAlone: [],
                            cueTracks: 1, cuesToMove: 2, autoCueTracks: 0, askedCueTracks: 1,
                            cueFollowThresholdMs: 20, blockedCueTracks: 0, unknownOriginTracks: 0,
                            cuesCannotMoveTracks: 1};
        fake.cueReview = [{changeId: "restore:one", subject: "One, Artist", moves: 2, largestMoveMs: 31,
                           moveCues: false, chosen: false, cannotMove: ""},
                          {changeId: "restore:two", subject: "Two, Artist", moves: 1, largestMoveMs: 12,
                           moveCues: false, chosen: false,
                           cannotMove: "DeviceLibrary and Device Library Plus hold different cue points"}];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("On 1 track the cue points Analyse again moved cannot go back with the "
                                         + "grid, for the reason given below. Saved, the grid goes back and those cue "
                                         + "points stay where they are, so they no longer sit on it.") >= 0,
               dialog.detailText);
        const list = findChild(dialog, "restoreCueTracks");
        tryVerify(() => list.itemAtIndex(1) !== null, 2000, "a row per track");
        const free = list.itemAtIndex(0);
        const stuck = list.itemAtIndex(1);
        compare(findChild(free, "restoreCueSwitch").enabled, true, "a track whose cue points can go back");
        compare(findChild(free, "restoreCueCannotMove").visible, false, "no reason under it");
        // #453: its switch off, the page says what that means.
        const stays = findChild(free, "restoreCuesStayNote");
        verify(stays.visible, "the switch off is explained beside it");
        compare(stays.text, "With the switch off, the cue points stay where they are now and may end up off the beat.");
        compare(findChild(stuck, "restoreCuesStayNote").visible, false, "not where the reason says more");
        const stuckSwitch = findChild(stuck, "restoreCueSwitch");
        compare(stuckSwitch.enabled, false, "the switch of a track whose cue points cannot go back is disabled");
        compare(stuckSwitch.checked, false, "and off");
        const reason = findChild(stuck, "restoreCueCannotMove");
        verify(reason.visible, "the reason is shown under it");
        compare(reason.text, "Its cue points cannot go back: DeviceLibrary and Device Library Plus hold different "
                             + "cue points.");
        mouseClick(stuckSwitch);
        verify(!calledWith(fake, "move:restore:two:true"), "a disabled switch asks nothing: " + fake.calls.join(","));
    }

    // #453: tracks without a cue switch whose original grid would move the
    // beat from under cue points set since are listed, each with its own
    // "Restore the beat grid anyway", off; the line above says what the
    // save does with them.
    function test_dialogGridOverCuesHasItsOwnTick() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 2, tracks: 2, leftAlone: [],
                            cueTracks: 0, cuesToMove: 0, autoCueTracks: 0, askedCueTracks: 0,
                            cueFollowThresholdMs: 20, blockedCueTracks: 0, unknownOriginTracks: 0,
                            gridOverCuesTracks: 2};
        fake.gridOverCuesReview = [{changeId: "restore:one", subject: "One, Artist", offBeat: 2, anyway: false},
                                   {changeId: "restore:two", subject: "Two, Artist", offBeat: 0, anyway: false}];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("On 2 tracks the original grid would move the beat from under cue points "
                                         + "set on today's grid, or could not be compared with them. They keep "
                                         + "the analysis they have unless you tick them below; ticked, their cue points stay where they are now.") >= 0,
               dialog.detailText);
        verify(dialog.detailText.indexOf("\u2014") < 0 && dialog.detailText.indexOf("--") < 0, "no dashes");
        const list = findChild(dialog, "restoreGridOverCuesTracks");
        verify(list.visible, "the tracks are listed");
        const boxes = findChildren(list, "restoreGridAnywayBox");
        compare(boxes.length, 2, "a tick per track");
        compare(boxes[0].text, "Restore the beat grid anyway");
        compare(boxes[0].checked, false, "off by default");
        compare(boxes[1].checked, false);
        const notes = findChildren(list, "restoreGridOverCuesNote");
        compare(notes[0].text, "Its original grid would move the beat under 2 cue points set on today's grid.");
        compare(notes[1].text, "Its original grid could not be compared with the cue points on the track.");
        tryVerify(() => boxes[0].width > 0 && boxes[0].height > 0, 2000, "the tick is shown");
        waitForRendering(list);
        mouseClick(boxes[0]);
        verify(calledWith(fake, "anyway:restore:one:true"), "calls: " + fake.calls.join(","));
        tryCompare(findChildren(list, "restoreGridAnywayBox")[0], "checked", true);
    }

    // The header names both reasons, in the singular too.
    function test_dialogGridOverCuesHeaderSingular() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 1, tracks: 1, leftAlone: [],
                            cueTracks: 0, cuesToMove: 0, autoCueTracks: 0, askedCueTracks: 0,
                            cueFollowThresholdMs: 20, blockedCueTracks: 0, unknownOriginTracks: 0,
                            gridOverCuesTracks: 1};
        fake.gridOverCuesReview = [{changeId: "restore:two", subject: "Two, Artist", offBeat: 0, anyway: false}];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("On 1 track the original grid would move the beat from under cue points "
                                         + "set on today's grid, or could not be compared with them. It keeps the "
                                         + "analysis it has unless you tick it below; ticked, its cue points stay "
                                         + "where they are now.") >= 0,
               dialog.detailText);
    }

    function findChildren(parent, name) {
        const found = [];
        const walk = item => {
            if (!item) {
                return;
            }
            if (item.objectName === name) {
                found.push(item);
            }
            const kids = item.children ?? [];
            for (let i = 0; i < kids.length; i++) {
                walk(kids[i]);
            }
        };
        walk(parent);
        return found;
    }

    // The rows keep some room between their boxes, and a list longer than
    // its space shows a scroll bar that covers none of the text.
    function test_dialogCueRowsHaveRoom() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        const review = count => {
            const rows = [];
            for (let i = 0; i < count; ++i) {
                rows.push({changeId: "restore:" + i, subject: "Track " + i, moves: 1, largestMoveMs: 4,
                           moveCues: true, chosen: false});
            }
            return rows;
        };
        fake.lastRestore = {playlist: "Warm Up", staged: 30, tracks: 30, leftAlone: [],
                            cueTracks: 30, cuesToMove: 30, autoCueTracks: 30, askedCueTracks: 0,
                            cueFollowThresholdMs: 10, blockedCueTracks: 0, unknownOriginTracks: 0};
        fake.cueReview = review(3);
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        const list = findChild(dialog, "restoreCueTracks");
        tryVerify(() => list.itemAtIndex(1) !== null, 2000, "a row per track");
        const box = index => findChild(list.itemAtIndex(index), "restoreCueSwitch");
        const top = index => box(index).mapToItem(list, 0, 0).y;
        tryVerify(() => top(1) - top(0) - box(0).height >= Theme.tightSpacing, 2000, "room between two boxes");
        const figureRight = () => {
            const figure = findChild(list.itemAtIndex(0), "restoreCueFigure");
            return figure.mapToItem(list, figure.width, 0).x;
        };
        tryVerify(() => Math.abs(figureRight() - list.width) <= 1, 2000, "a short list uses the full width");
        tryCompare(list.ScrollBar.vertical, "visible", false, 2000, "and has no scroll bar");

        fake.cueReview = review(30);
        tryVerify(() => list.count === 30 && list.contentHeight > list.height + 1, 2000, "a long list scrolls");
        tryCompare(list.ScrollBar.vertical, "visible", true, 2000, "and shows its scroll bar");
        tryVerify(() => list.itemAtIndex(0) !== null && figureRight() <= list.ScrollBar.vertical.x + 0.5, 2000,
                  "beside the text, not over it");
    }

    // Ticking a box leaves the list where it is scrolled to and the
    // keyboard on that box; Move none and Move all still set every box,
    // the one ticked by hand too.
    function test_dialogTogglingKeepsThePlace() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {followsChoices: true});
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        const rows = [];
        for (let i = 0; i < 30; ++i) {
            rows.push({changeId: "restore:" + i, subject: "Track " + i, moves: 1, largestMoveMs: 4, moveCues: true});
        }
        fake.lastRestore = {playlist: "Warm Up", staged: 30, tracks: 30, leftAlone: [], cueTracks: 30};
        fake.cueReview = rows;
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        const list = findChild(dialog, "restoreCueTracks");
        tryVerify(() => list.count === 30 && list.contentHeight > list.height + 1, 2000, "a long list");
        verify(waitForPolish(list.Window.window));
        list.positionViewAtIndex(15, ListView.Center);
        const box = index => {
            const row = list.itemAtIndex(index);
            return row ? findChild(row, "restoreCueSwitch") : null;
        };
        tryVerify(() => box(15) !== null);
        const place = list.contentY;
        verify(place > 0, "scrolled down");
        const ticked = box(15);
        mouseClick(ticked);
        verify(calledWith(fake, "move:restore:15:false"), fake.calls.join(","));
        waitForRendering(list, 200);
        compare(list.contentY, place, "the list stays where it was");
        compare(box(15), ticked, "the same box");
        compare(ticked.checked, false);
        compare(box(14).checked, true, "the others as they were");
        ticked.forceActiveFocus(Qt.OtherFocusReason);
        keyClick(Qt.Key_Space);
        compare(ticked.checked, true, "by the keyboard too");
        compare(ticked.activeFocus, true, "the box keeps the keyboard");
        compare(list.contentY, place);

        const allAre = (state) => {
            for (let i = 0; i < 30; ++i) {
                list.positionViewAtIndex(i, ListView.Contain);
                tryVerify(() => box(i) !== null && box(i).checked === state, 2000, "box " + i + " is " + state);
            }
        };
        mouseClick(findChild(dialog, "restoreCuesAllOff"));
        compare(ticked.checked, false, "Move none, on a box ticked by hand");
        allAre(false);
        mouseClick(findChild(dialog, "restoreCuesAllOn"));
        allAre(true);

        // Tab past the last box in sight brings the next one into view.
        list.positionViewAtBeginning();
        box(0).forceActiveFocus(Qt.OtherFocusReason);
        for (let i = 1; i <= 12; ++i) {
            keyClick(Qt.Key_Tab);
            tryVerify(() => box(i) !== null && box(i).activeFocus, 2000, "Tab goes to box " + i);
            const y = box(i).mapToItem(list, 0, 0).y;
            verify(y >= -1 && y + box(i).height <= list.height + 1, "box " + i + " is in view: " + y);
        }

        // Opened again, the list starts at its top.
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        tryVerify(() => list.atYBeginning, 2000, "at the top again");
    }

    // Tab and Shift+Tab go from box to box at once, the rows not made yet
    // included, past the boxes that cannot be used, and leave the list only
    // at either end. Qt's own Tab knew only the rows made so far: offscreen
    // a quick Tab from the last box in sight left the list.
    function test_dialogTabWalksTheBoxes() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {followsChoices: true});
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        const stuck = [0, 8, 9, 29];
        const rows = [];
        for (let i = 0; i < 30; ++i) {
            rows.push({changeId: "restore:" + i, subject: "Track " + i, moves: 1, largestMoveMs: 4, moveCues: true,
                       cannotMove: stuck.indexOf(i) >= 0 ? "the two libraries hold different cue points" : ""});
        }
        fake.lastRestore = {playlist: "Warm Up", staged: 30, tracks: 30, leftAlone: [], cueTracks: 30};
        fake.cueReview = rows;
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        const list = findChild(dialog, "restoreCueTracks");
        tryVerify(() => list.count === 30 && list.contentHeight > list.height + 1, 2000, "a long list");
        const box = index => {
            const row = list.itemAtIndex(index);
            return row ? findChild(row, "restoreCueSwitch") : null;
        };
        const focused = () => list.Window.window.activeFocusItem;
        const inView = index => {
            const y = box(index).mapToItem(list, 0, 0).y;
            return y >= -1 && y + box(index).height <= list.height + 1;
        };
        const usable = [];
        for (let i = 0; i < 30; ++i) {
            if (stuck.indexOf(i) < 0) {
                usable.push(i);
            }
        }

        // In from the button above, at the first usable box.
        tryVerify(() => box(0) !== null, 2000, "the first row is made");
        const above = findChild(dialog, "restoreCuesAllOff");
        above.forceActiveFocus(Qt.TabFocusReason);
        for (let n = 0; n < usable.length; ++n) {
            keyClick(Qt.Key_Tab);
            const i = usable[n];
            verify(box(i) !== null && box(i).activeFocus, "Tab goes to box " + i + ", not " + focused());
            verify(inView(i), "box " + i + " is in view");
        }
        keyClick(Qt.Key_Tab);
        const below = findChild(dialog.footer, "restoreTakeBackButton");
        compare(focused(), below, "Tab after the last usable box leaves the list");

        // And back, in at the last usable box, wherever the list is.
        list.positionViewAtBeginning();
        for (let n = usable.length - 1; n >= 0; --n) {
            keyClick(Qt.Key_Backtab, Qt.ShiftModifier);
            const i = usable[n];
            verify(box(i) !== null && box(i).activeFocus, "Shift+Tab goes to box " + i + ", not " + focused());
            verify(inView(i), "box " + i + " is in view");
        }
        keyClick(Qt.Key_Backtab, Qt.ShiftModifier);
        compare(focused(), above, "Shift+Tab before the first usable box leaves the list");

        // In at the first one from the end of the list too.
        list.positionViewAtEnd();
        keyClick(Qt.Key_Tab);
        verify(box(usable[0]) !== null && box(usable[0]).activeFocus, "Tab comes in at the first, not " + focused());

        // With nothing to take back, OK is the button below the list.
        fake.lastRestore = {playlist: "Warm Up", staged: 0, alreadyStaged: 30, tracks: 30, leftAlone: [], cueTracks: 30};
        findChild(dialog.footer, "restoreOkButton").forceActiveFocus(Qt.TabFocusReason);
        keyClick(Qt.Key_Backtab, Qt.ShiftModifier);
        verify(box(28) !== null && box(28).activeFocus, "Shift+Tab from OK goes to box 28, not " + focused());
    }

    function test_dialogNothingStaged() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const host = createTemporaryObject(dialogComponent, testCase, {controller: fake});
        const dialog = host.dialog;
        fake.lastRestore = {playlist: "Warm Up", staged: 0, tracks: 1,
                            leftAlone: [{name: "one.wav", why: "Analyse again of it waits to be saved"}],
                            cueTracks: 0, cuesToMove: 0, autoCueTracks: 0, askedCueTracks: 0,
                            cueFollowThresholdMs: 20};
        fake.cueReview = [];
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "No track of \"Warm Up\" can get its original analysis back.");
        verify(dialog.detailText.indexOf("cue point stays") < 0 && dialog.detailText.indexOf("on the stick before") < 0
                   && dialog.detailText.indexOf("cannot go back with the grid") < 0,
               "no line for what is not there: " + dialog.detailText);
        compare(findChild(dialog, "restoreTakeBackButton").visible, false, "nothing to take back");
        compare(findChild(dialog, "restoreCueTracks").visible, false, "no cue switches");
        verify(findChild(dialog, "restoreLeftAloneLabel").text.indexOf("one.wav") >= 0);
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
        verify(!calledWith(fake, "drop"), "OK keeps what is staged");
    }
}
