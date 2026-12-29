// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The menu of several selected tracks in Browse (#564): what it offers for
// which tracks, and that each entry is one call for all of them. The page
// with the fixture's tracks (row i has the id i + 1) and a playlist
// controller that only writes down what it is asked; what those calls stage
// is in playlist_edit_batch_test.cpp.
TestCase {
    id: testCase
    name: "TracksMenu"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    Component {
        id: pageComponent
        ScanPage {}
    }
    // The page as the app holds it: in a stack in an ApplicationWindow.
    Component {
        id: appWindowComponent
        ApplicationWindow {
            property alias stack: pageStack
            property alias keys: windowKeys
            width: 1000
            height: 700
            visible: true
            StackView {
                id: pageStack
                anchors.fill: parent
                // keyClick() of the TestCase goes to the test's own window.
                TestEvent { id: windowKeys }
            }
        }
    }
    Component {
        id: fakeEditsComponent
        QtObject {
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: []
            property var pendingAdditions: ({})
            property var pendingRemovals: ({})
            property var pendingMoves: ({})
            property string lastAddPlaylist: ""
            // The files staged to leave the playlist shown, and how many of
            // those staged into one are moves.
            property var leaving: []
            property int moves: 0
            property var calls: []
            signal pendingChanged()
            function files(tracks) {
                return tracks.map(track => track.filePath).join(",");
            }
            function addTracksToPlaylist(rekordboxPath, enginePath, playlist, tracks, moveFrom, titles, moveFromTitles) {
                calls.push("add " + tracks.length + " " + playlist + " from '" + moveFrom + "': " + files(tracks));
                return true;
            }
            function removeTracksFromPlaylist(rekordboxPath, enginePath, playlist, tracks, titles) {
                compare(Object.keys(tracks[0]).sort().join(","), "filePath,title");
                calls.push("remove " + tracks.length + " " + playlist + ": " + files(tracks));
                return true;
            }
            function keepTracksOutOfPlaylist(playlist, tracks) {
                calls.push("keep out " + tracks.length + " " + playlist + ": " + files(tracks));
            }
            function keepTracksInPlaylist(playlist, tracks) {
                calls.push("keep in " + tracks.length + " " + playlist + ": " + files(tracks));
            }
            function keepPositionsInPlaylist(playlist, tracks) {
                calls.push("keep places " + tracks.length + " " + playlist + ": " + files(tracks));
            }
            function movesAmong(playlist, tracks) { return Math.min(moves, tracks.length); }
            function preparesDeleteQuestion() { return false; }
            function planDeleteTrack() { calls.push("delete"); }
            // The files staged to be deleted, and those that go with a playlist.
            property var chosen: []
            property var going: []
            function planDeleteTracks(rekordboxPath, enginePath, tracks, asked) {
                calls.push("delete " + tracks.length + ": " + files(tracks));
                return true;
            }
            function keepTracks(tracks) { calls.push("keep " + tracks.length + ": " + files(tracks)); }
            function isPlaylistStaged(playlist) { return false; }
            function isNewPlaylistStaged(name) { return newPlaylists.indexOf(name) >= 0; }
            function isTrackChosenForDelete(filePath) { return chosen.indexOf(filePath) >= 0; }
            function isTrackDeleteStaged(filePath) { return chosen.indexOf(filePath) >= 0 || going.indexOf(filePath) >= 0; }
            function isRemovalStaged(playlist, filePath) { return leaving.indexOf(filePath) >= 0; }
            function isAdditionStaged(playlist, filePath) {
                return (pendingAdditions[playlist] ?? []).indexOf(filePath) >= 0;
            }
        }
    }

    property string lastPlaylistBefore: ""
    function init() {
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
    }
    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        browseFixture.restore();
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    // In the test's window, or on the stack of an appWindowComponent.
    function makePage(trackCount, stack) {
        browseFixture.holdCues(trackCount, true, true);
        const properties = {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings};
        const page = stack ? stack.push(pageComponent, properties, StackView.Immediate)
                           : createTemporaryObject(pageComponent, testCase, properties);
        page.playlistSidebarOpen = false;
        const edits = createTemporaryObject(fakeEditsComponent, testCase);
        page.playlistEditController = edits;
        const controller = findChild(page, "scanController");
        const t = {page: page, tracks: controller.tracks, controller: controller, edits: edits,
                   list: findChild(page, "trackListView"), one: findChild(page, "trackMenu"),
                   several: findChild(page, "tracksMenu")};
        verify(t.several !== null, "several tracks have a menu");
        tryCompare(t.list, "count", trackCount, 30000);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false, 30000);
        settle(t);
        return t;
    }
    function settle(t) {
        verify(waitForPolish(t.page.Window.window), "laid out");
        waitForRendering(t.page);
    }
    function trackRow(t, index) {
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out row " + index);
        return t.list.itemAtIndex(index);
    }
    function clickRow(t, index, button, modifiers) {
        settle(t);
        const row = trackRow(t, index);
        mouseClick(row, 200, row.height / 2, button ?? Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    // The first `count` rows, and the menu of all of them.
    function openMenu(t, count) {
        clickRow(t, 0);
        clickRow(t, count - 1, Qt.LeftButton, Qt.ShiftModifier);
        compare(t.tracks.selectedCount, count);
        clickRow(t, count - 1, Qt.RightButton);
        tryCompare(t.several, "opened", true);
        compare(t.one.visible, false);
    }
    function entry(menu, name) {
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (item !== null && item.objectName === name) {
                return item;
            }
        }
        return null;
    }
    function pick(t, item) {
        // Not whether it is visible: an entry of a closed submenu never is.
        verify(item !== null && item.enabled, "it can be picked");
        item.triggered();
        t.several.close();
        tryCompare(t.several, "visible", false);
    }
    // As a person does, once the menu is drawn: before, its list is not laid
    // out for the entries it has now, and a click below what it shows closes
    // it. That the entry was hit is checked by itself.
    function clickEntry(t, item) {
        settle(t);
        waitForRendering(item);
        const view = t.several.contentItem;
        tryVerify(() => {
            const at = item.mapToItem(view, item.width / 2, item.height / 2);
            return item.height > 0 && view.contains(at);
        }, 5000, item.objectName + " is in sight");
        const hits = createTemporaryObject(spyComponent, testCase, {target: item, signalName: "triggered"});
        mouseClick(item);
        tryCompare(t.several, "visible", false);
        compare(hits.count, 1, "the click was on " + item.objectName);
    }
    function paths(t, count) {
        return t.tracks.selectedTracks().slice(0, count).map(track => track.filePath);
    }

    function test_whichMenuOpens() {
        const t = makePage(6);
        openMenu(t, 3);
        t.several.close();
        tryCompare(t.several, "visible", false);
        // The Menu key: of all of them too. A closed menu gives the keys back
        // to the list in the app's window; in the test's plain one Qt 6.8
        // gives them to nobody (test_theKeysAreTheListsAfterAMenu).
        t.page.focusTrackList();
        keyClick(Qt.Key_Menu);
        tryCompare(t.several, "opened", true);
        t.several.close();
        tryCompare(t.several, "visible", false);
        compare(t.tracks.selectedCount, 3);
        // A row outside: its own, and by its button the others stay selected.
        const button = findChild(trackRow(t, 4), "trackRowMenuButton");
        mouseClick(button);
        tryCompare(t.one, "opened", true);
        compare(t.one.row.sourceId, "5");
        compare(t.several.visible, false);
        compare(t.tracks.selectedCount, 3);
        t.one.close();
        tryCompare(t.one, "visible", false);
        clickRow(t, 4, Qt.RightButton);
        tryCompare(t.one, "opened", true);
        compare(t.tracks.selectedCount, 1);
        t.one.close();
        tryCompare(t.one, "visible", false);
    }

    // Closing a menu leaves the keys where they were: with the list.
    function test_theKeysAreTheListsAfterAMenu() {
        const app = createTemporaryObject(appWindowComponent, testCase);
        app.requestActivate();
        tryCompare(app, "active", true);
        const t = makePage(6, app.stack);
        openMenu(t, 3);
        compare(t.list.activeFocus, false, "the menu has them");
        t.several.close();
        tryCompare(t.several, "visible", false);
        tryCompare(t.list, "activeFocus", true);
        app.keys.keyClick(Qt.Key_Menu, Qt.NoModifier, -1);
        tryCompare(t.several, "opened", true);
        t.several.close();
        tryCompare(t.several, "visible", false);
    }

    function test_whatOnlyOneTrackHasSaysSo() {
        const t = makePage(6);
        openMenu(t, 5);
        const expected = {
            tracksDetailsItem: "Track Details (select one track)",
            tracksMergeItem: "Merge with another track... (select one track)",
            tracksFindMatchingItem: "Find matching tracks (select one track)",
        };
        for (const name in expected) {
            const item = entry(t.several, name);
            verify(item !== null && item.visible, name);
            compare(item.text, expected[name]);
            compare(item.enabled, false, name);
        }
        // All tracks shown: nothing to remove them from.
        compare(entry(t.several, "tracksRemoveItem").visible, false);
        compare(entry(t.several, "tracksDontImportItem").visible, false);
    }

    // One question for all; what goes already is counted out, and with all
    // of them staged the entry is the way back.
    function test_deleteFromStickIsOneCall() {
        const t = makePage(6);
        openMenu(t, 5);
        const item = entry(t.several, "tracksDeleteItem");
        const files = paths(t, 5);
        compare(item.visible, true);
        compare(item.text, "Delete 5 Tracks from Stick...");
        clickEntry(t, item);
        compare(t.edits.calls.join("; "), "delete 5: " + files.join(","));

        t.edits.calls = [];
        t.edits.chosen = files.slice(0, 2);
        ++t.edits.pendingRevision;
        openMenu(t, 5);
        compare(item.text, "Delete 3 of 5 Tracks from Stick...");
        t.edits.chosen = files;
        ++t.edits.pendingRevision;
        compare(item.text, "Keep 5 Tracks on Stick");
        pick(t, item);
        compare(t.edits.calls.join("; "), "keep 5: " + files.join(","));

        t.edits.chosen = [];
        t.edits.going = files;
        ++t.edits.pendingRevision;
        openMenu(t, 5);
        compare(item.text, "Delete from Stick... (they go with their playlist)");
        compare(item.enabled, false);
    }

    function test_removeIsOneCall() {
        const t = makePage(6);
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        openMenu(t, 5);
        const item = entry(t.several, "tracksRemoveItem");
        compare(item.text, "Remove 5 Tracks from \"Held Playlist\"");
        const files = paths(t, 5);
        // A real click: the menu closes by itself, and forgets its tracks.
        clickEntry(t, item);
        compare(t.several.tracks.length, 0);
        compare(t.edits.calls.join("; "), "remove 5 Held Playlist: " + files.join(","));
    }

    // Those that leave already are not removed again; with no other one
    // left, the entry is their way back.
    function test_thoseLeavingAreKept() {
        const t = makePage(6);
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        openMenu(t, 5);
        const item = entry(t.several, "tracksRemoveItem");
        const files = paths(t, 5);
        t.edits.leaving = files.slice(0, 2);
        ++t.edits.pendingRevision;
        compare(item.text, "Remove 3 of 5 Tracks from \"Held Playlist\"");
        pick(t, item);
        compare(t.edits.calls.join("; "), "remove 3 Held Playlist: " + files.slice(2).join(","));

        t.edits.calls = [];
        t.edits.leaving = files;
        ++t.edits.pendingRevision;
        openMenu(t, 5);
        compare(item.visible, true);
        compare(item.text, "Keep 5 Tracks in \"Held Playlist\"");
        pick(t, item);
        compare(t.edits.calls.join("; "), "keep in 5 Held Playlist: " + files.join(","));
    }

    function test_keepAtTheirPlacesIsOneCall() {
        const t = makePage(6);
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        clickRow(t, 0);
        const files = t.tracks.selectedTracks().map(track => track.filePath);
        clickRow(t, 1);
        files.push(t.tracks.selectedTracks()[0].filePath);
        t.edits.pendingMoves = {"Held Playlist": files.map(file => ({filePath: file, toIndex: 4}))};
        ++t.edits.pendingRevision;
        openMenu(t, 6);
        const item = entry(t.several, "tracksKeepPositionItem");
        compare(item.visible, true);
        compare(item.text, "Keep 2 of 6 Tracks at Their Places in \"Held Playlist\"");
        pick(t, item);
        compare(t.edits.calls.length, 1);
        verify(t.edits.calls[0].indexOf("keep places 2 Held Playlist: ") === 0, t.edits.calls[0]);
        for (const file of files) {
            verify(t.edits.calls[0].indexOf(file) > 0, file);
        }
    }

    // Added all at once, those that are not in it yet; all of them in it,
    // the same entry takes them back.
    function test_addToIsOneCall() {
        const t = makePage(6);
        t.edits.newPlaylists = ["Fresh"];
        t.edits.lastAddPlaylist = "Fresh";
        openMenu(t, 5);
        const files = paths(t, 5);
        const last = entry(t.several, "tracksAddToLastItem");
        compare(last.text, "Add 5 Tracks to \"Fresh\"");
        const menu = findChild(t.page, "tracksAddToMenu");
        compare(menu.title, "Add 5 Tracks to...");
        const fresh = entry(menu, "tracksAddTo_Fresh");
        compare(fresh.text, "Fresh");
        compare(fresh.checked, false);
        t.edits.pendingAdditions = {"Fresh": files.slice(0, 2)};
        compare(fresh.checked, false, "two of five are not all");
        pick(t, fresh);
        compare(t.edits.calls.join("; "), "add 3 Fresh from '': " + files.slice(2).join(","));

        t.edits.calls = [];
        t.edits.pendingAdditions = {"Fresh": files};
        openMenu(t, 5);
        compare(entry(menu, "tracksAddTo_Fresh").checked, true);
        compare(entry(t.several, "tracksAddToLastItem").text, "Don't Add 5 Tracks to \"Fresh\"");
        // All of them moves, they stay where they are.
        t.edits.moves = 5;
        ++t.edits.pendingRevision;
        compare(entry(t.several, "tracksAddToLastItem").text, "Don't Move 5 Tracks to \"Fresh\"");
        t.edits.moves = 4;
        ++t.edits.pendingRevision;
        compare(entry(t.several, "tracksAddToLastItem").text, "Don't Add 5 Tracks to \"Fresh\"");
        pick(t, entry(t.several, "tracksAddToLastItem"));
        compare(t.edits.calls.join("; "), "keep out 5 Fresh: " + files.join(","));
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }
    // The entries live as long as the page: closed, they do not look at
    // what is staged. Open, with many tracks and playlists, it is read once
    // for all of them.
    function test_whatIsStagedIsReadWhileItIsOpen() {
        const t = makePage(1500);
        const lists = [];
        for (let i = 0; i < 200; ++i) {
            lists.push("List " + i);
        }
        t.edits.newPlaylists = lists;
        openMenu(t, 2);
        const menu = findChild(t.page, "tracksAddToMenu");
        t.several.close();
        tryCompare(t.several, "visible", false);
        const item = entry(menu, "tracksAddTo_List 7");
        verify(item !== null);
        const spy = createTemporaryObject(spyComponent, testCase, {target: item, signalName: "placesChanged"});
        compare(spy.valid, true);
        t.tracks.selectAll();
        const all = t.tracks.selectedTracks();
        compare(all.length, 1500);
        const files = all.map(track => track.filePath);
        const start = Date.now();
        t.edits.pendingRemovals = {"Held Playlist": files};
        ++t.edits.pendingRevision;
        compare(spy.count, 0, "closed, it is not read");
        const closed = Date.now();
        t.several.tracks = all;
        compare(item.places.left.length, 1500);
        const opened = Date.now();
        t.edits.pendingAdditions = {"List 7": files};
        ++t.edits.pendingRevision;
        compare(item.places.staged.length, 1500);
        const edited = Date.now();
        t.several.tracks = [];
        console.log("1500 tracks, 200 playlists: closed", closed - start, "ms, opened", opened - closed, "ms, edited",
                    edited - opened, "ms");
        verify(edited - start < 10000, "it took " + (edited - start) + " ms");
    }

    // It acts on those it can, and says on how many.
    function test_aMixedSelection() {
        const t = makePage(6);
        t.edits.newPlaylists = ["Fresh"];
        const streaming = {sourceId: "s", filePath: "", title: "Stream", playlistNames: [], streamingSource: "TIDAL",
                           pendingImport: false, importChangeId: "", recording: false};
        clickRow(t, 0);
        clickRow(t, 1, Qt.LeftButton, Qt.ShiftModifier);
        const two = t.tracks.selectedTracks();
        t.several.tracks = two.concat([streaming]);
        const menu = findChild(t.page, "tracksAddToMenu");
        compare(menu.title, "Add 2 of 3 Tracks to...");
        t.several.tracks = [streaming, streaming];
        compare(t.several.addable.length, 0);
        compare(entry(t.several, "tracksAddToNoneItem").text, "Add to... (streaming tracks, no local file)");
        const waiting = Object.assign({}, two[0], {pendingImport: true, importChangeId: "c1"});
        t.several.tracks = [waiting, waiting];
        compare(entry(t.several, "tracksAddToNoneItem").text, "Add to... (after saving)");
        t.several.tracks = [waiting, streaming];
        compare(entry(t.several, "tracksAddToNoneItem").text, "Add to... (not for these tracks)");
    }

    // The entries of "Add to" are kept as their playlists come and go: one
    // destroyed while a style's list still held it crashed Browse once.
    function test_theEntriesAreKept() {
        const t = makePage(4);
        t.edits.newPlaylists = ["Fresh", "Other"];
        openMenu(t, 2);
        const menu = findChild(t.page, "tracksAddToMenu");
        const fresh = entry(menu, "tracksAddTo_Fresh");
        verify(fresh !== null);
        t.edits.newPlaylists = ["Other"];
        compare(entry(menu, "tracksAddTo_Fresh"), null);
        compare(entry(menu, "tracksAddTo_Other") !== null, true);
        t.edits.newPlaylists = ["Other", "Fresh"];
        compare(entry(menu, "tracksAddTo_Fresh"), fresh, "the same entry again");
        compare(menu.itemAt(1), fresh, "at its place");
    }
}
