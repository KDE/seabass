// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The selected tracks of Browse dragged to a playlist together (#564): the
// card says how many, a drop is one add or one move for all of them, and the
// ones the playlist has already stay as they are. One track's drag is in
// tst_ScanPagePopup.qml. Row i is "Held Track <1000 + i>", in "Held
// Playlist"; the first two are in "Some" as well.
TestCase {
    id: testCase
    name: "DragSeveral"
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
    Component {
        id: fakeEditsComponent
        QtObject {
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: ["Fresh"]
            property var pendingAdditions: ({})
            property var pendingRemovals: ({})
            property var pendingMoves: ({})
            property var calls: []
            property var added: []
            // Staged once the test says so, with stage(): the real one stages
            // after its look at the stick.
            signal pendingChanged()
            signal createStaged(string playlist)
            function numbers(tracks) {
                return tracks.map(track => track.filePath.replace(/^.*held-/, "").replace(".mp3", "")).join(",");
            }
            function addTracksToPlaylist(rekordboxPath, enginePath, playlist, tracks, moveFrom, titles, moveFromTitles) {
                calls.push((moveFrom.length > 0 ? "move from " + moveFrom : "add") + " to " + playlist + ": "
                           + numbers(tracks));
                added = added.concat(tracks.map(track => playlist + "|" + track.filePath));
                return true;
            }
            function addToPlaylist(rekordboxPath, enginePath, playlist, filePath) {
                calls.push("one to " + playlist + ": " + numbers([{filePath: filePath}]));
                return true;
            }
            function moveInPlaylist() { calls.push("reorder"); return true; }
            function moveTracksInPlaylist(rekordboxPath, enginePath, playlist, tracks) {
                calls.push("reorder " + playlist + ": "
                           + tracks.map(track => numbers([track]) + ">" + track.toIndex).join(","));
                return true;
            }
            function createPlaylist(rekordboxPath, enginePath, name) {
                calls.push("create " + name);
                createStaged(name);
                return true;
            }
            property bool staged: false
            function stage() {
                staged = true;
                pendingChanged();
            }
            function isPlaylistStaged(playlist) { return false; }
            function isNewPlaylistStaged(name) { return newPlaylists.indexOf(name) >= 0; }
            function isAdditionStaged(playlist, filePath) {
                return staged && added.indexOf(playlist + "|" + filePath) >= 0;
            }
            // "<playlist>|<file>" of those staged out of one before.
            property var leaving: []
            function isRemovalStaged(playlist, filePath) {
                return staged || leaving.indexOf(playlist + "|" + filePath) >= 0;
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

    function makePage(playlist) {
        browseFixture.holdCues(6, true, true, "", "Some@0-1");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const edits = createTemporaryObject(fakeEditsComponent, testCase);
        page.playlistEditController = edits;
        const controller = findChild(page, "scanController");
        const t = {page: page, controller: controller, tracks: controller.tracks, edits: edits,
                   list: findChild(page, "trackListView"), sidebar: findChild(page, "playlistList"),
                   card: findChild(page, "trackDragItem")};
        verify("tracks" in t.card, "the card carries several");
        tryCompare(t.list, "count", 6, 30000);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false, 30000);
        // A slow machine must not open the playlist on the way.
        t.sidebar.springLoadDelay = 60000;
        if (playlist !== undefined) {
            page.selectPlaylist(controller.playlistNames.indexOf(playlist) + 1, playlist, false);
        }
        waitForRendering(page);
        return t;
    }
    function trackRow(t, index) {
        verify(waitForPolish(t.page.Window.window), "laid out");
        tryVerify(() => t.list.itemAtIndex(index) !== null && t.list.itemAtIndex(index).height > 0, 5000);
        return t.list.itemAtIndex(index);
    }
    function clickRow(t, index, modifiers) {
        const row = trackRow(t, index);
        mouseClick(row, 200, row.height / 2, Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    function playlistRow(t, name) {
        let found = null;
        function walk(item) {
            if (item.acceptsTrackDrop !== undefined && item.name === name) {
                found = item;
            }
            for (let i = 0; i < item.children.length && found === null; ++i) {
                walk(item.children[i]);
            }
        }
        tryVerify(() => {
            found = null;
            walk(t.sidebar.contentItem);
            return found !== null && found.height > 0;
        }, 5000, "a sidebar row for " + name);
        return found;
    }
    // Pressed on the row, past the threshold and onto the middle of
    // `target`, in steps: a DropArea hears only of moves after the start.
    function drag(row, target) {
        mousePress(row, 200, row.height / 2, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, 200 - 6 * i, row.height / 2 + 2 * i, 0, Qt.LeftButton);
        }
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 4; i >= 0; --i) {
            mouseMove(row, p.x + i * 12 + 1, p.y + i * 6, 0, Qt.LeftButton);
        }
    }
    function drop(row, target, modifiers) {
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    function choose(t, name) {
        const choices = findChild(t.card, "dropChoices");
        verify(waitForPolish(choices), "the card's buttons are laid out");
        const button = findChild(t.card, name);
        verify(button.visible, name + " is offered");
        button.clicked();
        tryCompare(t.card, "visible", false);
    }
    function calls(t) {
        return t.edits.calls.join("; ");
    }

    function test_theSelectedTracksGoTogether() {
        const t = makePage("Held Playlist");
        clickRow(t, 1);
        clickRow(t, 3, Qt.ShiftModifier);
        const row = trackRow(t, 2);
        const target = playlistRow(t, "Fresh");
        drag(row, target);
        compare(t.page.dragging, true);
        compare(t.tracks.selectedCount, 3, "a drag from one of them keeps them");
        compare(t.card.title, "Held Track 1002", "the grabbed one in front");
        compare(findChild(t.card, "dragCount").visible, true);
        compare(findChild(t.card, "dragCount").text, "3 tracks");
        drop(row, target);
        compare(t.card.confirming, true);
        compare(calls(t), "", "asked first");
        compare(findChild(t.card, "dropAddButton").text, "Add 3 Tracks to \"Fresh\"");
        compare(findChild(t.card, "dropMoveButton").text, "Move 3 Tracks to \"Fresh\"");
        compare(findChild(t.card, "dropAlreadyInLabel").visible, false);
        choose(t, "dropMoveButton");
        compare(calls(t), "move from Held Playlist to Fresh: 1001,1002,1003", "one move, in the list's order");
    }

    function test_aRowOutsideTheSelectionGoesAlone() {
        const t = makePage();
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        const row = trackRow(t, 4);
        const target = playlistRow(t, "Fresh");
        drag(row, target);
        compare(t.tracks.selectedCount, 1);
        compare(findChild(t.card, "dragCount").visible, false);
        drop(row, target);
        compare(findChild(t.card, "dropAddButton").text, "Add to \"Fresh\"");
        choose(t, "dropAddButton");
        compare(calls(t), "one to Fresh: 1004");
    }

    function test_thoseItHasAlreadyStay() {
        const t = makePage("Held Playlist");
        clickRow(t, 0);
        clickRow(t, 4, Qt.ShiftModifier);
        const target = playlistRow(t, "Some");
        let row = trackRow(t, 0);
        drag(row, target);
        drop(row, target);
        compare(t.card.confirming, true);
        compare(findChild(t.card, "dropAlreadyInLabel").visible, true);
        compare(findChild(t.card, "dropAlreadyInLabel").text, "2 of 5 are already in \"Some\" and stay as they are");
        compare(findChild(t.card, "dropAddButton").text, "Add 3 Tracks to \"Some\"");
        choose(t, "dropAddButton");
        compare(calls(t), "add to Some: 1002,1003,1004");

        // All of them there: nothing to add, and no order to change.
        t.edits.calls = [];
        t.tracks.clearSelection();
        clickRow(t, 0);
        clickRow(t, 1, Qt.ControlModifier);
        row = trackRow(t, 0);
        drag(row, target);
        drop(row, target, Qt.ShiftModifier);
        compare(t.card.confirming, true, "asked in spite of Shift");
        compare(findChild(t.card, "dropAlreadyInLabel").text, "All 2 are already in \"Some\"");
        compare(findChild(t.card, "dropAddButton").visible, false);
        compare(findChild(t.card, "dropMoveButton").visible, false);
        compare(findChild(t.card, "dropMoveToEndButton").visible, false);
        choose(t, "dropCancelButton");
        compare(calls(t), "");
    }

    // Shift or Ctrl at the drop choose at once; the note says how many once
    // they are staged.
    function test_chosenAtTheDrop() {
        const t = makePage("Held Playlist");
        const target = playlistRow(t, "Fresh");
        clickRow(t, 0);
        clickRow(t, 1, Qt.ShiftModifier);
        const row = trackRow(t, 0);
        drag(row, target);
        drop(row, target, Qt.ControlModifier);
        compare(calls(t), "move from Held Playlist to Fresh: 1000,1001");
        const note = findChild(t.page, "dropNote");
        compare(note.visible, false, "not before it is staged");
        t.edits.stage();
        tryCompare(note, "visible", true);
        compare(note.text, "2 tracks moved to \"Fresh\"");
    }

    // Unasked, the note says as well what the card would have.
    function test_theNoteSaysWhoStays() {
        const t = makePage("Held Playlist");
        const target = playlistRow(t, "Some");
        clickRow(t, 0);
        clickRow(t, 4, Qt.ShiftModifier);
        const row = trackRow(t, 0);
        drag(row, target);
        drop(row, target, Qt.ControlModifier);
        compare(calls(t), "move from Held Playlist to Some: 1002,1003,1004");
        t.edits.stage();
        const note = findChild(t.page, "dropNote");
        tryCompare(note, "visible", true);
        compare(note.text, "3 tracks moved to \"Some\"\n2 are in it already and stay where they are.");
    }

    // One staged to leave the target is not in it after Save: a drop adds
    // it again, as the menu does.
    function test_oneThatLeavesTheTargetIsAddedAgain() {
        const t = makePage("Held Playlist");
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        t.edits.leaving = ["Some|" + t.tracks.selectedTracks()[0].filePath];
        const target = playlistRow(t, "Some");
        const row = trackRow(t, 0);
        drag(row, target);
        drop(row, target);
        compare(findChild(t.card, "dropAlreadyInLabel").text, "1 of 3 are already in \"Some\" and stay as they are");
        choose(t, "dropAddButton");
        compare(calls(t), "add to Some: 1000,1002");
    }

    // A track that cannot come along is named on the card.
    function test_whoDoesNotComeAlongIsSaid() {
        const t = makePage();
        t.controller.setStagedImport({revision: 1, playlist: "", isNew: false, atIndex: -1, landed: [], rows: [
            {changeId: "addcue:import-track:/Contents/New/new.mp3", existing: false,
             filePath: "/nonexistent/HELD/Contents/New/new.mp3", title: "New", artist: "Newcomer", album: "First",
             durationSeconds: 200, bpm: 0, key: "", artworkPath: "", bitrate: 320, playlists: [], changeIds: []}]});
        tryCompare(t.list, "count", 7);
        t.tracks.selectAll();
        const rows = t.tracks.selectedTracks();
        let index = 0;
        while (rows[index].pendingImport === true) {
            ++index;
        }
        const row = trackRow(t, index);
        const target = playlistRow(t, "Fresh");
        drag(row, target);
        compare(findChild(t.card, "dragCount").text, "6 tracks");
        const label = findChild(t.card, "dragLeftOutLabel");
        compare(label.visible, true);
        compare(label.text, "1 of the 7 selected tracks stays as it is: 1 waiting to be imported.");
        drop(row, target);
        choose(t, "dropAddButton");
        // The next drag has nothing of it.
        t.tracks.clearSelection();
        const next = trackRow(t, index + 1);
        drag(next, target);
        compare(label.visible, false);
        drop(next, target);
        compare(t.card.confirming, true);
        t.card.close();
    }

    function test_escapeKeepsTheSelection() {
        const t = makePage("Held Playlist");
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        const row = trackRow(t, 0);
        const target = playlistRow(t, "Fresh");
        drag(row, target);
        compare(t.page.dragging, true);
        keyClick(Qt.Key_Escape);
        compare(t.page.dragging, false);
        drop(row, target);
        compare(calls(t), "");
        compare(t.tracks.selectedCount, 3);
    }

    // The tracks dropped on "New Playlist..." go with a cancel, and are not
    // in the next new one.
    function test_aNewPlaylistCancelled() {
        const t = makePage();
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        const row = trackRow(t, 1);
        const create = findChild(t.page, "createPlaylistRow");
        drag(row, create);
        drop(row, create);
        const dialog = findChild(t.page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true);
        dialog.reject();
        tryCompare(dialog, "visible", false);
        compare(calls(t), "");
        dialog.open();
        tryCompare(dialog, "opened", true);
        findChild(t.page, "newPlaylistNameField").text = "Brand New";
        dialog.accept();
        compare(calls(t), "create Brand New");
        compare(t.tracks.selectedCount, 3);
    }

    function test_aNewPlaylistTakesThemAll() {
        const t = makePage();
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        const row = trackRow(t, 1);
        const create = findChild(t.page, "createPlaylistRow");
        drag(row, create);
        drop(row, create);
        const dialog = findChild(t.page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true);
        findChild(t.page, "newPlaylistNameField").text = "Brand New";
        dialog.accept();
        compare(calls(t), "create Brand New; add to Brand New: 1000,1001,1002");
    }

    // Row `from` pressed and held over gap `gap`, on the end of the row above
    // it: there it opens, and stays open. Over the header first, as a gap open
    // further up would have the rows below it a row lower. Gives the point.
    function dragInList(t, from, gap) {
        const row = trackRow(t, from);
        mousePress(row, 200, row.height / 2, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, 200 - 6 * i, row.height / 2 + 2 * i, 0, Qt.LeftButton);
        }
        const area = findChild(t.page, "trackDropArea");
        mouseMove(t.list, 200, -12, 0, Qt.LeftButton);
        tryCompare(area, "containsDrag", false);
        const at = Qt.point(200, Math.max(2, (gap - 0.25) * t.page.rowHeight - t.list.contentY));
        for (let i = 4; i >= 0; --i) {
            mouseMove(t.list, at.x + 12 * i, at.y, 0, Qt.LeftButton);
        }
        tryVerify(() => area.containsDrag && Math.abs(area.drag.y - at.y) < 2, 3000, "held there");
        return at;
    }
    // Within the playlist they land together at the gap, in the list's
    // order, as one call.
    function test_withinThePlaylist_data() {
        return [{tag: "apart, down", rows: [1, 3], gap: 5, call: "1001>4,1003>4"},
                {tag: "apart, up", rows: [2, 4], gap: 1, call: "1002>1,1004>2"},
                {tag: "to the end", rows: [0, 1], gap: 6, call: "1000>5,1001>5"},
                {tag: "the first is there already", rows: [1, 4], gap: 1, call: "1001>-1,1004>2"},
                {tag: "they stand there", rows: [1, 2], gap: 2, stays: true, call: ""}];
    }
    function test_withinThePlaylist(data) {
        const t = makePage("Held Playlist");
        clickRow(t, data.rows[0]);
        clickRow(t, data.rows[1], Qt.ControlModifier);
        compare(t.tracks.selectedCount, 2);
        const at = dragInList(t, data.rows[0], data.gap);
        const gap = findChild(t.page, "playlistDropGap");
        compare(gap.gapIndex, data.stays ? -1 : data.gap);
        if (!data.stays) {
            compare(findChild(gap, "dropGapLabel").text, "Move 2 tracks here");
        }
        mouseRelease(t.list, at.x, at.y, Qt.LeftButton);
        compare(t.card.confirming, false, "nothing to ask");
        tryCompare(t.card, "visible", false);
        compare(calls(t), data.call.length > 0 ? "reorder Held Playlist: " + data.call : "");
        compare(t.tracks.selectedCount, 2);
    }

    // A move staged for one of them goes with its new one, so the places are
    // counted without it.
    function test_withinThePlaylistAfterAMove() {
        const t = makePage("Held Playlist");
        t.edits.pendingMoves = {"Held Playlist": [{filePath: trackRow(t, 0).filePath, toIndex: 3},
                                                  {filePath: trackRow(t, 5).filePath, toIndex: 0}]};
        const shown = () => [0, 1, 2, 3, 4, 5].map(i => t.list.itemAtIndex(i))
            .map(row => row === null ? "" : t.edits.numbers([row])).join(",");
        tryVerify(() => shown() === "1005,1001,1002,1003,1000,1004", 5000, shown());
        // 1000 and 1002, behind 1005.
        clickRow(t, 2);
        clickRow(t, 4, Qt.ControlModifier);
        const at = dragInList(t, 2, 1);
        compare(findChild(t.page, "playlistDropGap").gapIndex, 1);
        mouseRelease(t.list, at.x, at.y, Qt.LeftButton);
        // Without its first move 1000 is second: 1005,1000,1001,1002,...
        compare(calls(t), "reorder Held Playlist: 1002>2,1000>2");
    }

    // One row dragged again, that another was moved past since: that one is
    // moved again too, or it would not stay where it is shown.
    function test_oneWithinThePlaylistAfterAMovePastIt() {
        const t = makePage("Held Playlist");
        t.edits.pendingMoves = {"Held Playlist": [{filePath: trackRow(t, 0).filePath, toIndex: 3},
                                                  {filePath: trackRow(t, 5).filePath, toIndex: 1}]};
        const shown = () => [0, 1, 2, 3, 4, 5].map(i => t.list.itemAtIndex(i))
            .map(row => row === null ? "" : t.edits.numbers([row])).join(",");
        tryVerify(() => shown() === "1001,1005,1002,1003,1000,1004", 5000, shown());
        const at = dragInList(t, 4, 1);
        compare(findChild(t.page, "playlistDropGap").gapIndex, 1);
        mouseRelease(t.list, at.x, at.y, Qt.LeftButton);
        compare(calls(t), "reorder Held Playlist: 1000>1,1005>2");
        // The same by its card's "Move to the end".
        t.edits.calls = [];
        t.card.filePath = trackRow(t, 4).filePath;
        t.card.moveToEndChosen("Held Playlist");
        compare(calls(t), "reorder Held Playlist: 1005>2,1000>5");
    }

    // Sorted another way, a row's place is no place in the playlist.
    function test_sortedNothingMoves() {
        const t = makePage("Held Playlist");
        t.page.sortField = "title";
        clickRow(t, 0);
        clickRow(t, 1, Qt.ShiftModifier);
        const at = dragInList(t, 0, 4);
        compare(findChild(t.page, "playlistDropGap").gapIndex, -1);
        mouseRelease(t.list, at.x, at.y, Qt.LeftButton);
        tryCompare(t.card, "visible", false);
        compare(calls(t), "");
    }

    // Another playlist opened on the way: its list takes them, at its end.
    function test_theListOfAnotherPlaylistTakesThem() {
        const t = makePage("Held Playlist");
        clickRow(t, 0);
        clickRow(t, 3, Qt.ShiftModifier);
        const row = trackRow(t, 0);
        t.sidebar.springLoadDelay = 100;
        drag(row, playlistRow(t, "Some"));
        tryCompare(t.page, "shownPlaylist", "Some");
        const hint = findChild(t.card, "dragHint");
        compare(hint.text, "Opened \"Some\": drop to add them at its end");
        t.sidebar.springLoadDelay = 60000;
        // The row it began on is gone with its list: by the scene.
        const p = t.list.mapToItem(testCase, t.list.width / 2, t.list.height / 2);
        for (let i = 4; i >= 0; --i) {
            mouseMove(testCase, p.x + 6 * i, p.y + 3 * i, 0, Qt.LeftButton);
        }
        // The drop areas hear of a move only once the events are handled.
        tryCompare(hint, "text", "Drop to add at the end of \"Some\"");
        mouseRelease(testCase, p.x, p.y, Qt.LeftButton);
        compare(t.card.confirming, true);
        compare(t.card.targetPlaylist, "Some");
        compare(t.card.targetIndex, -1);
        choose(t, "dropAddButton");
        compare(calls(t), "add to Some: 1002,1003");
    }
}
