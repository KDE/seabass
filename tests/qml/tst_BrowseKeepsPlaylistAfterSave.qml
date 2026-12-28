// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse with the real controllers on a copy of the anonymized fixture:
// the playlist open when Save is pressed is still open once the stick has
// been read again, under the path it has now when the save renamed it or
// moved it into a folder; one the save deleted leaves "All tracks" (#400).
TestCase {
    id: testCase
    name: "BrowseKeepsPlaylistAfterSave"
    width: 1000
    height: 560
    visible: true
    when: windowShown

    // The window's one message card (#546): a page says what it did to the
    // nearest sayDone above it, here as Main.qml's window does.
    ToastHost {
        id: toastHost
        objectName: "toastHost"
        anchors.fill: parent
        z: 2000
    }
    function sayDone(text, options) {
        toastHost.say(text, options);
    }

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: stackComponent
        StackView {
            width: 1000
            height: 560
            initialItem: Item {}
        }
    }
    Component {
        id: browseComponent
        ScanPage { stickLabel: "TESTSTICK" }
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    function init() {
        toastHost.clear();
        realAppSettings.lastPlaylistName = "";
    }
    function cleanup() {
        EditSessionRegistry.discardAll();
        realAppSettings.lastPlaylistName = "";
    }

    // Browse on a fresh copy of the fixture, read, showing the top-level
    // playlist with the most tracks, picked as the sidebar picks it
    // (remembered) or as a restore does (`remember` false: not remembered).
    // `prepare` changes the copy before it is read.
    function browse(remember, prepare) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        // The fixture's rekordbox has two top-level playlists called
        // "Playlist": a drag within the top level would be refused when it
        // is dropped (#384), so the second gets a title of its own.
        verify(stickFixture.tellRekordboxTwinsApart(stick) > 0, "the rekordbox twins get titles of their own");
        if (prepare !== undefined) {
            prepare(stick);
        }
        const pioneer = stick + "/PIONEER";
        const stack = createTemporaryObject(stackComponent, testCase);
        const page = stack.push(browseComponent, {rekordboxPath: pioneer, enginePath: stick + "/Engine Library",
                                                  playbackController: realPlayback,
                                                  appSettingsController: realAppSettings});
        tryCompare(stack, "busy", false);
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "the stick is read");
        // Playlists whose name no other playlist has in any library: an
        // edit of a name two playlists share is refused.
        const counts = {};
        for (const library of ["rekordbox", "engine"]) {
            const seen = {};
            for (const n of stickFixture.playlistsIn(stick, library)) {
                seen[n] = (seen[n] ?? 0) + 1;
            }
            for (const n in seen) {
                counts[n] = Math.max(counts[n] ?? 0, seen[n]);
            }
        }
        const names = scan.playlistNames.filter(n => (counts[n] ?? 0) <= 1 && n.indexOf("/") < 0
                                                && scan.playlistNames.indexOf(n) === scan.playlistNames.lastIndexOf(n));
        names.sort((a, b) => (scan.playlistTrackCounts[b] ?? 0) - (scan.playlistTrackCounts[a] ?? 0));
        const playlist = names[0];
        page.selectPlaylist(scan.playlistNames.indexOf(playlist) + 1, playlist, remember);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 20, 30000, "the playlist's tracks are listed");
        waitForRendering(page);
        return {stick: stick, pioneer: pioneer, engine: stick + "/Engine Library", stack: stack, page: page,
                scan: scan, list: list, sidebar: findChild(page, "playlistList"), playlist: playlist, names: names,
                session: EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer))};
    }

    function trackRow(t, index) {
        t.list.positionViewAtIndex(index, ListView.Contain);
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item !== undefined && item.width > 0 && item.height > 0;
        }, 5000, "the track list has a laid out row " + index);
        waitForRendering(t.list);
        return t.list.itemAtIndex(index);
    }
    function findPlaylistRow(t, name) {
        let found = null;
        function walk(item) {
            if (found !== null) {
                return;
            }
            if (item.acceptsTrackDrop !== undefined && item.name === name) {
                found = item;
                return;
            }
            for (let i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        }
        walk(t.sidebar.contentItem);
        return found;
    }
    // The sidebar's row for `name`, scrolled into sight.
    function playlistRow(t, name) {
        tryVerify(() => {
            const item = findPlaylistRow(t, name);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out sidebar row for " + name);
        const row = findPlaylistRow(t, name);
        const top = row.mapToItem(t.sidebar, 0, 0).y;
        if (top < 0 || top + row.height > t.sidebar.height) {
            t.sidebar.contentY = Math.max(t.sidebar.originY, Math.min(t.sidebar.contentY + top - t.sidebar.height / 2,
                t.sidebar.originY + t.sidebar.contentHeight - t.sidebar.height));
            waitForRendering(t.sidebar);
        }
        return findPlaylistRow(t, name);
    }
    function grabPoint(row) {
        return Qt.point(Theme.iconSizeNormal + 3 * Theme.rowSpacing, row.height / 2);
    }
    function edited(t) {
        tryCompare(t.page.playlistEditController, "busy", false, 60000);
        const message = findChild(t.page, "playlistEditMessage");
        verify(!message.opened, "no edit refused: " + message.headline);
    }
    // One more change waits for Save than `before`.
    function staged(t, before, what) {
        tryVerify(() => t.session.pendingCount > before, 10000, what + " is staged");
        edited(t);
    }

    // The pointer on the track list, clear of the sidebar, where the case
    // before may have left it: resting on a playlist there it brings up that
    // playlist's summary card, over the rows a press is for. The card goes
    // once the pointer has left, as it does for a person on the way here.
    // So does what the last save said on the window's card: a click on it
    // would only send it away.
    function pointerToTheTracks(t) {
        const toast = toastHost;
        toast.dismiss();
        tryCompare(toast.cardItem, "visible", false);
        mouseMove(t.list, t.list.width - 40, t.list.height / 2);
        tryVerify(() => !t.sidebar.summaryShown && (t.sidebar.summaryPopup === null || !t.sidebar.summaryPopup.visible),
                  5000, "no summary card over the tracks");
    }

    // A real drag of track row `from` to the line above row `to`, held there
    // until the gap opens, let go, and the card's Move chosen.
    function moveTrackByDrag(t, from, to) {
        pointerToTheTracks(t);
        const before = t.session.pendingCount;
        const row = trackRow(t, from);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        const line = t.list.itemAtIndex(to);
        verify(line !== null);
        const at = line.mapToItem(row, grabPoint(line).x, 0);
        for (let i = 1; i <= 3; ++i) {
            mouseMove(row, at.x - 40 * (3 - i), at.y + 1, 0, Qt.LeftButton);
        }
        mouseMove(row, at.x, at.y + 1, 0, Qt.LeftButton);
        const gap = findChild(t.page, "playlistDropGap");
        tryVerify(() => gap.gapIndex >= 0, 3000, "the gap opens");
        mouseRelease(row, at.x, at.y + 1, Qt.LeftButton);
        tryCompare(findChild(t.page, "trackDragItem"), "visible", false, 3000);
        staged(t, before, "the move");
    }

    // Right click on track row `index`, and "Remove from" in its menu.
    function removeTrackByMenu(t, index) {
        pointerToTheTracks(t);
        const before = t.session.pendingCount;
        const row = trackRow(t, index);
        const start = grabPoint(row);
        mouseClick(row, start.x, start.y, Qt.RightButton);
        const menu = findChild(t.page, "trackMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(menu, "removeFromPlaylistItem");
        verify(item.visible && item.enabled);
        waitForRendering(item);
        mouseClick(item);
        tryCompare(menu, "visible", false);
        staged(t, before, "the removal");
    }

    // A real drag of sidebar row `name` to the line above row `before`.
    function movePlaylistByDrag(t, name, before) {
        const pending = t.session.pendingCount;
        const row = playlistRow(t, name);
        const target = playlistRow(t, before);
        // Scrolling to the second may have taken the first out of sight.
        const rowTop = row.mapToItem(t.sidebar, 0, 0).y;
        const targetTop = target.mapToItem(t.sidebar, 0, 0).y;
        verify(rowTop >= 0 && rowTop + row.height <= t.sidebar.height, name + " is in sight: " + rowTop);
        mousePress(row, row.width / 2, row.height / 2, Qt.LeftButton);
        mouseMove(row, row.width / 2 + 2, row.height / 2 + 14, 20, Qt.LeftButton);
        mouseMove(row, row.width / 2 + 4, row.height / 2 + 20, 20, Qt.LeftButton);
        const p = target.mapToItem(row, target.width / 2, 3);
        mouseMove(row, p.x, p.y - 4, 20, Qt.LeftButton);
        mouseMove(row, p.x, p.y, 20, Qt.LeftButton);
        mouseRelease(row, p.x, p.y, Qt.LeftButton);
        staged(t, pending, "the playlist move");
    }

    // Save, and wait until the stick has been read again and the list is
    // up again.
    function saveAndReread(t) {
        let summary = null;
        const done = (result) => { summary = result; };
        t.session.saveFinished.connect(done);
        t.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        tryVerify(() => !t.scan.busy, 120000, "the stick is read again");
        let count = -1;
        tryVerify(() => {
            const same = t.list.count === count;
            count = t.list.count;
            return same;
        }, 10000, "the rows are back");
        tryCompare(t.session, "pendingCount", 0, 10000);
        wait(200);
    }

    // The page shows `playlist`: the sidebar's pick, the header and the rows.
    function showsPlaylist(t, playlist, what) {
        verify(t.scan.playlistNames.indexOf(playlist) >= 0, playlist + " is on the stick (" + what + ")");
        compare(t.page.shownPlaylist, playlist, what + ": the playlist stays open");
        compare(t.page.selectedPlaylistIndex, t.scan.playlistNames.indexOf(playlist) + 1, what + ": its row is picked");
        compare(t.page.currentPlaylistLabel, playlist, what + ": the header names it");
        const shown = t.list.count;
        verify(shown > 0, what + ": its tracks are listed");
        verify(shown < t.scan.totalTrackCount, what + ": not every track (" + shown + " of " + t.scan.totalTrackCount + ")");
        for (let i = 0; i < Math.min(shown, 5); ++i) {
            verify(trackRow(t, i).playlistNames.indexOf(playlist) >= 0, what + ": row " + i + " is in " + playlist);
        }
    }

    function test_aMovedTrackKeepsThePlaylist_data() {
        return [{tag: "picked in the sidebar", remember: true}, {tag: "restored, not remembered", remember: false}];
    }
    function test_aMovedTrackKeepsThePlaylist(data) {
        const t = browse(data.remember);
        moveTrackByDrag(t, 1, 4);
        saveAndReread(t);
        showsPlaylist(t, t.playlist, "after a track moved and Save");
    }

    // What the report did: a track moved, one removed, a playlist moved in
    // the sidebar, then Save.
    function test_theEditsOfTheReportKeepThePlaylist_data() {
        return [{tag: "picked in the sidebar", remember: true}, {tag: "restored, not remembered", remember: false}];
    }
    function test_theEditsOfTheReportKeepThePlaylist(data) {
        const t = browse(data.remember);
        moveTrackByDrag(t, 1, 4);
        removeTrackByMenu(t, 5);
        // Not one of the twins browse() told apart. The nearest below the
        // first row: movePlaylistByDrag needs both rows in sight, and the
        // sidebar shows about a dozen, "Artists" and "Albums" (#554) among
        // them.
        const first = t.scan.playlistTreeRows.find(r => r.depth === 0 && r.path !== t.playlist);
        const other = t.scan.playlistNames.find(n => n !== first.path && n !== t.playlist && n !== "Playlist"
                                                && !n.endsWith(" twin") && t.names.indexOf(n) >= 0);
        movePlaylistByDrag(t, other, first.name);
        saveAndReread(t);
        showsPlaylist(t, t.playlist, "after a move, a removal, a playlist moved and Save");
    }

    // The open playlist itself moved in the sidebar: to the top of its
    // level (its path stays), or into a new folder (its path is the
    // folder's then).
    function test_theOpenPlaylistMovedStaysOpen() {
        const t = browse(true);
        const first = t.scan.playlistTreeRows.find(r => r.depth === 0 && r.path !== t.playlist);
        movePlaylistByDrag(t, t.playlist, first.name);
        saveAndReread(t);
        showsPlaylist(t, t.playlist, "after the open playlist moved up and Save");
    }
    function test_theOpenPlaylistMovedIntoAFolderFollowsIt_data() {
        return [{tag: "picked in the sidebar", remember: true}, {tag: "restored, not remembered", remember: false}];
    }
    function test_theOpenPlaylistMovedIntoAFolderFollowsIt(data) {
        const t = browse(data.remember);
        const edits = t.page.playlistEditController;
        let pending = t.session.pendingCount;
        verify(edits.createFolder(t.pioneer, t.engine, "Box400"), edits.errorMessage);
        staged(t, pending, "the folder");
        pending = t.session.pendingCount;
        verify(edits.movePlaylist(t.pioneer, t.engine, [t.playlist], ["Box400"], ""), edits.errorMessage);
        staged(t, pending, "the move into the folder");
        saveAndReread(t);
        showsPlaylist(t, "Box400/" + t.playlist, "after the open playlist moved into a folder and Save");
        if (data.remember) {
            compare(realAppSettings.lastPlaylistName, "Box400/" + t.playlist, "the next visit opens it there");
        }
    }

    // Shows `playlist` with `count` tracks and gives their files, in order.
    function openPlaylist(t, playlist, count) {
        t.page.selectPlaylist(t.scan.playlistNames.indexOf(playlist) + 1, playlist, false);
        tryCompare(t.list, "count", count, 30000);
        const files = [];
        for (let i = 0; i < count; ++i) {
            files.push(trackRow(t, i).filePath);
        }
        return files;
    }
    function clickTrack(t, index, modifiers) {
        const row = trackRow(t, index);
        const at = grabPoint(row);
        mouseClick(row, at.x, at.y, Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    // A real drag of track row `from` onto the sidebar row `name`, and the
    // card's Move.
    function moveToPlaylistByDrag(t, from, name, text) {
        pointerToTheTracks(t);
        const before = t.session.pendingCount;
        playlistRow(t, name);  // scrolled into sight before the drag begins
        const row = trackRow(t, from);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        // Asked for only now: the sidebar may have made its rows anew since.
        const target = playlistRow(t, name);
        const at = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 4; i >= 0; --i) {
            mouseMove(row, at.x + 12 * i + 1, at.y + 6 * i, 0, Qt.LeftButton);
        }
        mouseRelease(row, at.x + 1, at.y, Qt.LeftButton);
        const card = findChild(t.page, "trackDragItem");
        tryCompare(card, "confirming", true);
        const move = findChild(card, "dropMoveButton");
        verify(waitForPolish(findChild(card, "dropChoices")), "the card's buttons are laid out");
        verify(move.visible, "Move is offered");
        compare(move.text, text);
        move.clicked();
        tryCompare(card, "visible", false);
        staged(t, before, "the move");
    }

    // Several tracks at once (#564), with nothing stood in for: selected,
    // removed with the key, kept again from the menu, then dragged into
    // another playlist, and what the stick has after Save.
    function test_severalTracksRemovedKeptAndMoved() {
        const actionBefore = realAppSettings.deleteKeyAction;
        realAppSettings.deleteKeyAction = "ask";
        try {
            removeKeepAndMoveSeveral();
        } finally {
            realAppSettings.deleteKeyAction = actionBefore;
        }
    }
    function removeKeepAndMoveSeveral() {
        const from = "Several 564";
        const to = "Crate 564";
        const t = browse(false, (stick) => {
            // Both hold the first track.
            compare(stickFixture.plantPlaylist(stick, from, ["rekordbox", "onelibrary"], 6).length, 6);
            compare(stickFixture.plantPlaylist(stick, to, ["rekordbox", "onelibrary"], 1).length, 1);
        });
        // Not to open the playlist the drag rests on.
        t.sidebar.springLoadDelay = 60000;
        const edits = t.page.playlistEditController;
        const files = openPlaylist(t, from, 6);
        const chosen = files.slice(1, 4);
        const others = files.filter(file => chosen.indexOf(file) < 0);
        const leaving = () => files.filter(file => edits.isRemovalStaged(from, file));
        pointerToTheTracks(t);

        clickTrack(t, 1);
        clickTrack(t, 3, Qt.ShiftModifier);
        compare(t.scan.tracks.selectedCount, 3);
        compare(t.session.pendingCount, 0);
        keyClick(Qt.Key_Delete);
        const dialog = findChild(t.page, "deleteKeyDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Take these 3 tracks out of \"" + from + "\", or delete them from the stick?");
        findChild(dialog, "deleteKeyRemoveButton").clicked();
        tryCompare(dialog, "visible", false);
        staged(t, 0, "the removal");
        compare(leaving(), chosen);
        compare(t.list.count, 6, "shown, struck through, until Save");

        const at = trackRow(t, 2);
        mouseClick(at, grabPoint(at).x, grabPoint(at).y, Qt.RightButton);
        const menu = findChild(t.page, "tracksMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(menu, "tracksRemoveItem");
        compare(item.text, "Keep 3 Tracks in \"" + from + "\"");
        waitForRendering(item);
        mouseClick(item);
        tryCompare(menu, "visible", false);
        tryCompare(t.session, "pendingCount", 0, 10000);
        compare(leaving(), []);
        compare(t.scan.tracks.selectedCount, 3, "still selected");

        moveToPlaylistByDrag(t, 2, to, "Move 3 Tracks to \"" + to + "\"");
        compare(leaving(), chosen);
        compare(files.filter(file => edits.isAdditionStaged(to, file)), chosen);
        saveAndReread(t);
        compare(t.page.shownPlaylist, from);
        compare(openPlaylist(t, from, 3), others);
        compare(openPlaylist(t, to, 4), [files[0]].concat(chosen), "at its end, in the order of the list");

        // Two of them deleted from the stick, from the menu.
        const before = t.scan.totalTrackCount;
        pointerToTheTracks(t);
        clickTrack(t, 1);
        clickTrack(t, 2, Qt.ShiftModifier);
        compare(t.scan.tracks.selectedCount, 2);
        const second = trackRow(t, 1);
        mouseClick(second, grabPoint(second).x, grabPoint(second).y, Qt.RightButton);
        tryCompare(menu, "opened", true);
        const deletes = findChild(menu, "tracksDeleteItem");
        compare(deletes.text, "Delete 2 Tracks from Stick...");
        waitForRendering(deletes);
        mouseClick(deletes);
        const question = findChild(t.page, "deleteTracksDialog");
        tryCompare(question, "opened", true, 60000);
        compare(question.headline, "Delete 2 tracks from this stick?");
        verify(question.detailText.indexOf("\n") < 0, "none is left out: " + question.detailText);
        compare(t.session.pendingCount, 0, "asked first");
        findChild(question, "deleteTracksButton").clicked();
        tryCompare(question, "visible", false);
        staged(t, 0, "the deletes");
        compare(t.session.pendingCount, 2);
        compare(files.filter(file => edits.isTrackChosenForDelete(file)), chosen.slice(0, 2));
        saveAndReread(t);
        compare(openPlaylist(t, to, 2), [files[0], chosen[2]]);
        compare(t.scan.totalTrackCount, before - 2, "no other track is gone");
    }

    // Row `from`, one of several selected, dragged to gap `gap` of the
    // list (as dragInList() in tst_DragSeveral.qml).
    // `again`: a move staged before is replaced, so none more waits.
    function dragToGap(t, from, gap, again) {
        const before = t.session.pendingCount - (again === true ? 1 : 0);
        const row = trackRow(t, from);
        const start = grabPoint(row);
        const x = row.mapToItem(t.list, start.x, 0).x;
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        // Over the header, with the list at its top: held near an edge it
        // would scroll under the pointer.
        mouseMove(t.list, x, -12, 0, Qt.LeftButton);
        tryCompare(findChild(t.page, "trackDropArea"), "containsDrag", false);
        t.list.positionViewAtBeginning();
        const y = Math.max(2, (gap - 0.25) * t.page.rowHeight - t.list.contentY);
        for (let i = 3; i >= 0; --i) {
            mouseMove(t.list, x + 12 * i, y, 0, Qt.LeftButton);
        }
        tryCompare(findChild(t.page, "playlistDropGap"), "gapIndex", gap);
        mouseRelease(t.list, x, y, Qt.LeftButton);
        tryCompare(findChild(t.page, "trackDragItem"), "visible", false, 3000);
        staged(t, before, "the move");
    }
    // Several dragged within their playlist: shown so at once, the same
    // on the stick after Save, and dragged again before Save too.
    function test_severalTracksReordered_data() {
        return [{tag: "once", again: false}, {tag: "twice before Save", again: true}];
    }
    function test_severalTracksReordered(data) {
        const name = "Several 564";
        const t = browse(false, (stick) => {
            compare(stickFixture.plantPlaylist(stick, name, ["rekordbox", "onelibrary"], 6).length, 6);
        });
        t.sidebar.springLoadDelay = 60000;
        const files = openPlaylist(t, name, 6);
        const order = numbers => numbers.map(i => files[i]);
        const shown = () => [0, 1, 2, 3, 4, 5].map(i => t.list.itemAtIndex(i)?.filePath);
        const showsOrder = (numbers, what) => {
            tryVerify(() => JSON.stringify(shown()) === JSON.stringify(order(numbers)), 10000, what);
        };
        pointerToTheTracks(t);
        clickTrack(t, 1);
        clickTrack(t, 3, Qt.ControlModifier);
        dragToGap(t, 3, 5);
        showsOrder([0, 2, 4, 1, 3, 5], "together before the last");
        let wanted = [0, 2, 4, 1, 3, 5];
        if (data.again) {
            pointerToTheTracks(t);
            clickTrack(t, 1);
            clickTrack(t, 3, Qt.ControlModifier);
            const before = t.session.pendingCount;
            verify(before === 2, "two moves wait: " + before);
            dragToGap(t, 3, 0);
            wanted = [2, 1, 0, 4, 3, 5];
            showsOrder(wanted, "again, to the top");
            compare(t.session.pendingCount, 3, "one of them moved again");
        }
        saveAndReread(t);
        compare(openPlaylist(t, name, 6), order(wanted), "and so it is on the stick");
    }

    // What the list shows after a drag is what Save writes, whatever else
    // waits: a track above that is to leave, or a move past the one dragged.
    function test_theOrderShownIsSaved_data() {
        return [{tag: "one leaves, several dragged", leaves: 0, rows: [4, 5], drags: [[4, 2]], shown: [0, 1, 4, 5, 2, 3]},
                {tag: "one leaves, one dragged", leaves: 0, rows: [], drags: [[5, 2]], shown: [0, 1, 5, 2, 3, 4]},
                {tag: "one leaves, kept after all", leaves: 0, kept: true, rows: [], drags: [[5, 2]],
                 shown: [0, 1, 5, 2, 3, 4]},
                {tag: "dragged again", leaves: -1, rows: [], drags: [[0, 4], [5, 1], [4, 1]], shown: [1, 0, 5, 2, 3, 4]}];
    }
    function test_theOrderShownIsSaved(data) {
        const name = "Order 564";
        const t = browse(false, (stick) => {
            compare(stickFixture.plantPlaylist(stick, name, ["rekordbox", "onelibrary"], 6).length, 6);
        });
        t.sidebar.springLoadDelay = 60000;
        const files = openPlaylist(t, name, 6);
        if (data.leaves >= 0) {
            removeTrackByMenu(t, data.leaves);
        }
        pointerToTheTracks(t);
        data.rows.forEach((row, i) => clickTrack(t, row, i > 0 ? Qt.ControlModifier : Qt.NoModifier));
        data.drags.forEach((drag, i) => {
            pointerToTheTracks(t);
            dragToGap(t, drag[0], drag[1], i > 1);
        });
        const shown = () => [0, 1, 2, 3, 4, 5].map(i => files.indexOf(t.list.itemAtIndex(i)?.filePath));
        tryVerify(() => JSON.stringify(shown()) === JSON.stringify(data.shown), 10000, "shown where it was dropped");
        const edits = t.page.playlistEditController;
        if (data.kept === true) {
            edits.keepInPlaylist(name, files[data.leaves]);
        }
        const saved = data.shown.filter(i => i !== data.leaves || data.kept === true);
        saveAndReread(t);
        compare(openPlaylist(t, name, saved.length).map(file => files.indexOf(file)), saved, "and so it is on the stick");
    }

    // The row selected when Save is pressed is still selected (#564), also
    // where the save gives the playlist another path; in another playlist
    // that lists the track too, it is not.
    function test_theSelectedRowStaysSelected_data() {
        return [{tag: "the playlist stays", folder: false}, {tag: "the playlist moved into a folder", folder: true}];
    }
    function test_theSelectedRowStaysSelected(data) {
        const t = browse(true);
        removeTrackByMenu(t, 1);
        if (data.folder) {
            const edits = t.page.playlistEditController;
            let pending = t.session.pendingCount;
            verify(edits.createFolder(t.pioneer, t.engine, "Box564"), edits.errorMessage);
            staged(t, pending, "the folder");
            pending = t.session.pendingCount;
            verify(edits.movePlaylist(t.pioneer, t.engine, [t.playlist], ["Box564"], ""), edits.errorMessage);
            staged(t, pending, "the move into the folder");
        }
        const row = trackRow(t, 5);
        const id = row.sourceId;
        mouseClick(row, grabPoint(row).x, row.height / 2);
        compare(t.scan.tracks.isSelected(id), true);
        saveAndReread(t);
        showsPlaylist(t, (data.folder ? "Box564/" : "") + t.playlist, "after Save");
        compare(t.scan.tracks.selectedCount, 1);
        compare(t.scan.tracks.isSelected(id), true, "the same track");
        compare(t.scan.tracks.currentSourceId, id);
        t.page.selectPlaylist(0, "", false);
        verify(t.scan.tracks.indexOfSourceId(id) >= 0, "All tracks lists it");
        compare(t.scan.tracks.selectedCount, 0);
    }

    // A playlist whose own title holds a "/" ("Box400/Slash", at the top
    // level) beside a folder of its leading name ("Box400", holding
    // "Inner"), as Engine DJ can make them: a move of the folder leaves the
    // playlist where it is, and open (#324).
    function test_aSlashInATitleIsNoFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Box400/Slash"], "slash.mp3").length > 0);
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Box400", "Inner"], "inner.mp3").length > 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const stack = createTemporaryObject(stackComponent, testCase);
        const page = stack.push(browseComponent, {format: "engine", rekordboxPath: pioneer, enginePath: engine,
                                                  playbackController: realPlayback,
                                                  appSettingsController: realAppSettings});
        tryCompare(stack, "busy", false);
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "the stick is read");
        const slashed = "Box400/Slash";
        const row = scan.playlistTreeRows.find(r => r.path === slashed);
        verify(row !== undefined && row.depth === 0 && row.name === slashed, "a top-level playlist titled " + slashed);
        verify(scan.playlistNames.indexOf("Box400/Inner") >= 0, "the folder Box400 holds Inner");
        page.selectPlaylist(scan.playlistNames.indexOf(slashed) + 1, slashed, false);
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 1, 30000, "the playlist's own track is listed");
        const t = {stick: stick, pioneer: pioneer, engine: engine, stack: stack, page: page, scan: scan, list: list,
                   session: EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer))};
        const edits = page.playlistEditController;
        let pending = t.session.pendingCount;
        verify(edits.createFolder(pioneer, engine, "Crate400"), edits.errorMessage);
        staged(t, pending, "the folder");
        pending = t.session.pendingCount;
        verify(edits.movePlaylist(pioneer, engine, ["Box400"], ["Crate400"], ""), edits.errorMessage);
        staged(t, pending, "the folder's move");
        saveAndReread(t);
        verify(scan.playlistNames.indexOf("Crate400/Box400/Inner") >= 0, "the folder moved: " + scan.playlistNames.join(", "));
        compare(page.shownPlaylist, slashed, "the playlist titled " + slashed + " stays open");
        compare(page.selectedPlaylistIndex, scan.playlistNames.indexOf(slashed) + 1, "its row is picked");
        compare(list.count, 1, "its own track is listed");
        compare(trackRow(t, 0).title, "slash.mp3");
    }

    function test_theOpenPlaylistRenamedFollowsTheNewName_data() {
        return [{tag: "picked in the sidebar", remember: true}, {tag: "restored, not remembered", remember: false}];
    }
    function test_theOpenPlaylistRenamedFollowsTheNewName(data) {
        const t = browse(data.remember);
        const edits = t.page.playlistEditController;
        const pending = t.session.pendingCount;
        const renamed = t.playlist + " 400";
        verify(edits.renamePlaylist(t.pioneer, t.engine, t.playlist, renamed, [renamed]), edits.errorMessage);
        staged(t, pending, "the rename");
        // Shown under its new name while the rename waits.
        tryCompare(t.page, "shownPlaylist", renamed);
        moveTrackByDrag(t, 1, 4);
        saveAndReread(t);
        showsPlaylist(t, renamed, "after the open playlist was renamed and Save");
        if (data.remember) {
            compare(realAppSettings.lastPlaylistName, renamed, "the next visit opens it under its new name");
        }
    }

    function test_theOpenPlaylistDeletedLeavesAllTracks_data() {
        return [{tag: "picked in the sidebar", otherPickedLast: false},
                {tag: "another playlist picked last", otherPickedLast: true}];
    }
    function test_theOpenPlaylistDeletedLeavesAllTracks(data) {
        const t = browse(!data.otherPickedLast);
        if (data.otherPickedLast) {
            realAppSettings.lastPlaylistName = t.names[1];
        }
        const edits = t.page.playlistEditController;
        const pending = t.session.pendingCount;
        verify(edits.deletePlaylist(t.pioneer, t.engine, t.playlist, [t.playlist]), edits.errorMessage);
        staged(t, pending, "the delete");
        saveAndReread(t);
        verify(t.scan.playlistNames.indexOf(t.playlist) < 0, "the playlist is gone");
        compare(t.page.shownPlaylist, "", "no playlist is open");
        compare(t.page.selectedPlaylistIndex, 0, "All tracks is picked");
        compare(t.page.currentPlaylistLabel, "All tracks");
        compare(t.list.count, t.scan.totalTrackCount, "every track is listed");
    }
}
