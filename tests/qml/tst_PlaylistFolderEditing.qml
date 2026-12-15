// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Moving playlists and folders in Browse's playlist list: the "New Folder..."
// entry, a row dragged onto a folder or between rows (what it asks of the
// host, the drop mark), drag off while the filter is on, a click that is
// still a click, and the staged moves and new folders shown before Save.
// Against a stand-in controller; the page's own wiring is in tst_ScanPage.
TestCase {
    id: testCase
    name: "PlaylistFolderEditing"
    width: 600
    height: 600
    visible: true
    when: windowShown

    function node(path, depth, folder, playlist) {
        const at = path.lastIndexOf("/");
        return {path: path, key: path, name: path.substring(at + 1), depth: depth, folder: folder,
                playlist: playlist, parent: at < 0 ? "" : path.substring(0, at)};
    }

    readonly property var sampleRows: [
        node("Sets", 0, true, false),
        node("Sets/Warmup", 1, false, true),
        node("Sets/Peak", 1, false, true),
        node("Solo", 0, false, true),
        node("Crate", 0, true, true),
        node("Crate/Inner", 1, false, true),
        node("Empty", 0, true, false)]

    Component {
        id: fakeScanComponent
        QtObject {
            property var playlistTreeRows: testCase.sampleRows
            property var playlistNames: playlistTreeRows.filter(r => r.playlist).map(r => r.path)
            property var collapsedPlaylistFolders: []
            property var playlistTrackCounts: ({"Sets/Warmup": 3, "Solo": 1, "Crate": 2, "Crate/Inner": 4})
            property int totalTrackCount: 10
            property var toggled: []
            function setPlaylistFolderCollapsed(key, closed) {
                toggled = toggled.concat([key + (closed ? ":closed" : ":open")]);
                const rest = collapsedPlaylistFolders.filter(k => k !== key);
                collapsedPlaylistFolders = closed ? rest.concat([key]) : rest;
            }
            function playlistSummary(name) { return ({count: 0}); }
        }
    }

    Component {
        id: listComponent
        PlaylistListView {
            width: 300
            height: 400
            canCreate: true
            treeDragEnabled: true
            property var picked: []
            property var moves: []
            property int folderAsks: 0
            onPlaylistPicked: (index, name) => picked = picked.concat([index + ":" + name])
            onNewFolderRequested: folderAsks++
            onTreeMoveRequested: (titles, parentTitles, before) => moves = moves.concat(
                [titles.join("/") + " > " + parentTitles.join("/") + " > " + before])
        }
    }

    function makeList(props) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {});
        const list = createTemporaryObject(listComponent, testCase, Object.assign({scanController: fake}, props || {}));
        verify(list !== null);
        waitForRendering(list);
        return {list: list, fake: fake};
    }

    function names(list) {
        return list.model.join("|");
    }

    function row(list, name) {
        const at = list.model.indexOf(name);
        verify(at >= 0, name + " is listed");
        list.positionViewAtIndex(at, ListView.Contain);
        const item = list.itemAtIndex(at);
        verify(item !== null, name + " has a row");
        return item;
    }

    // A point on a row, in the list's own coordinates: f is how far down
    // the row (0 top, 1 bottom).
    function at(list, name, f) {
        const r = row(list, name);
        return Qt.point(120, r.mapToItem(list, 0, 0).y + r.height * f);
    }

    function dragStart(list, name) {
        const p = at(list, name, 0.5);
        mousePress(list, p.x, p.y, Qt.LeftButton);
        // Past the drag threshold.
        mouseMove(list, p.x + 2, p.y + 14, 20, Qt.LeftButton);
        mouseMove(list, p.x + 4, p.y + 20, 20, Qt.LeftButton);
    }

    function dragTo(list, name, f) {
        const p = at(list, name, f);
        mouseMove(list, p.x, p.y - 4, 20, Qt.LeftButton);
        mouseMove(list, p.x, p.y, 20, Qt.LeftButton);
    }

    function drop(list) {
        mouseRelease(list, 0, 0, Qt.LeftButton);
    }

    // Drags a row to a place on another and lets go.
    function dragDrop(list, from, to, f) {
        dragStart(list, from);
        dragTo(list, to, f);
        drop(list);
    }

    function test_newFolderEntryIsBesideCreateNewPlaylistAndAsks() {
        const m = makeList();
        const create = findChild(m.list, "createPlaylistRow");
        const folder = findChild(m.list, "newFolderRow");
        verify(create !== null && folder !== null);
        compare(folder.contentItem.children[1].text, "New Folder...");
        verify(folder.visible);
        verify(Math.abs(folder.mapToItem(m.list, 0, 0).y - create.mapToItem(m.list, 0, 0).y) <= 32);
        mouseClick(folder);
        compare(m.list.folderAsks, 1);
        compare(m.list.picked.length, 0);
    }

    function test_newFolderEntryIsOnlyWhereCreatingIs() {
        const m = makeList({canCreate: false});
        verify(!findChild(m.list, "newFolderRow").visible);
    }

    function test_droppedOnTheMiddleOfAFolderItGoesLastInThatFolder() {
        const m = makeList();
        dragStart(m.list, "Solo");
        dragTo(m.list, "Sets", 0.5);
        verify(row(m.list, "Sets").moveDropTarget, "the folder is marked");
        verify(!findChild(m.list, "playlistDropLine").visible, "no line for a folder");
        drop(m.list);
        compare(m.list.moves.join(), "Solo > Sets > ");
        verify(!row(m.list, "Sets").moveDropTarget);
    }

    function test_aClosedFolderTakesItAndOpens() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        dragDrop(m.list, "Solo", "Sets", 0.5);
        compare(m.list.moves.join(), "Solo > Sets > ");
        compare(m.fake.collapsedPlaylistFolders.length, 0);
    }

    function test_aFolderCanBeDroppedIntoAFolder() {
        const m = makeList();
        dragDrop(m.list, "Empty", "Sets", 0.5);
        compare(m.list.moves.join(), "Empty > Sets > ");
    }

    function test_aPlaylistInAFolderIsNamedByTheTitlesFromTheTop() {
        const m = makeList();
        dragDrop(m.list, "Sets/Warmup", "Empty", 0.5);
        compare(m.list.moves.join(), "Sets/Warmup > Empty > ");
    }

    function test_droppedOnTheTopEdgeOfARowItGoesBeforeItInItsFolder() {
        const m = makeList();
        dragStart(m.list, "Solo");
        dragTo(m.list, "Sets/Peak", 0.2);
        const line = findChild(m.list, "playlistDropLine");
        verify(line.visible, "an insertion line");
        const peak = row(m.list, "Sets/Peak");
        verify(Math.abs(line.mapToItem(m.list, 0, line.height / 2).y - peak.mapToItem(m.list, 0, 0).y) <= 2);
        // Indented to the folder it goes into, not to the margin.
        verify(line.x > row(m.list, "Solo").mapToItem(m.list.contentItem, 8, 0).x);
        verify(!row(m.list, "Sets").moveDropTarget && !peak.moveDropTarget);
        drop(m.list);
        compare(m.list.moves.join(), "Solo > Sets > Peak");
    }

    function test_droppedOnTheLowerHalfOfAPlaylistItGoesBeforeTheNextSibling() {
        const m = makeList();
        dragDrop(m.list, "Empty", "Sets/Warmup", 0.8);
        compare(m.list.moves.join(), "Empty > Sets > Peak");
    }

    function test_droppedBelowTheLastInAFolderItGoesLastThere() {
        const m = makeList();
        dragDrop(m.list, "Solo", "Sets/Peak", 0.8);
        compare(m.list.moves.join(), "Solo > Sets > ");
    }

    function test_droppedBetweenTopLevelRowsItGoesToTheTopLevel() {
        const m = makeList();
        dragDrop(m.list, "Sets/Peak", "Crate", 0.1);
        compare(m.list.moves.join(), "Sets/Peak >  > Crate");
    }

    function test_droppedUnderAnOpenFolderRowItGoesFirstInThatFolder() {
        const m = makeList();
        dragDrop(m.list, "Solo", "Sets", 0.9);
        compare(m.list.moves.join(), "Solo > Sets > Warmup");
    }

    function test_droppedUnderAClosedFolderRowItGoesAfterTheFolder() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        dragDrop(m.list, "Empty", "Sets", 0.9);
        compare(m.list.moves.join(), "Empty >  > Solo");
    }

    function test_droppedAtTheEndOfTheTopLevelItGoesLast() {
        const m = makeList();
        dragDrop(m.list, "Solo", "Empty", 0.9);
        // A folder's lower edge: "Empty" holds nothing, so after it.
        compare(m.list.moves.join(), "Solo >  > ");
    }

    function test_whereItAlreadyIsOrIntoItselfAsksNothing() {
        const m = makeList();
        dragDrop(m.list, "Solo", "Solo", 0.2);
        dragDrop(m.list, "Solo", "Crate", 0.1);
        dragDrop(m.list, "Sets", "Sets/Warmup", 0.5);
        dragDrop(m.list, "Sets", "Sets", 0.5);
        compare(m.list.moves.length, 0);
        compare(m.list.picked.length, 0);
    }

    function test_theRowsOfTheListWithoutATreeAreNoTargets() {
        const m = makeList();
        dragStart(m.list, "Solo");
        const p = at(m.list, "All tracks", 0.5);
        mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
        verify(m.list.dropPlan === null);
        verify(!findChild(m.list, "playlistDropLine").visible);
        drop(m.list);
        compare(m.list.moves.length, 0);
    }

    function test_allTracksCannotBeDragged() {
        const m = makeList();
        const p = at(m.list, "All tracks", 0.5);
        mousePress(m.list, p.x, p.y, Qt.LeftButton);
        mouseMove(m.list, p.x, p.y + 20, 20, Qt.LeftButton);
        mouseMove(m.list, p.x, p.y + 40, 20, Qt.LeftButton);
        verify(!m.list.rowDragging);
        drop(m.list);
    }

    function test_noDragWhileTheFilterIsOn() {
        const m = makeList();
        m.list.searchQuery = "sol";
        verify(m.list.filtering);
        verify(!m.list.canMoveTree);
        dragStart(m.list, "Solo");
        verify(!m.list.rowDragging);
        const p = at(m.list, "Solo", 0.5);
        mouseMove(m.list, p.x, p.y + 60, 20, Qt.LeftButton);
        verify(m.list.dropPlan === null);
        drop(m.list);
        compare(m.list.moves.length, 0);
        // And back on once it is cleared.
        m.list.searchQuery = "";
        dragDrop(m.list, "Solo", "Sets", 0.5);
        compare(m.list.moves.join(), "Solo > Sets > ");
    }

    function test_noDragWhereTheHostDoesNotMove() {
        const m = makeList({treeDragEnabled: false});
        dragDrop(m.list, "Solo", "Sets", 0.5);
        compare(m.list.moves.length, 0);
    }

    function test_aClickStillTogglesAFolderAndPicksAPlaylist() {
        const m = makeList();
        const sets = at(m.list, "Sets", 0.5);
        mouseClick(m.list, sets.x, sets.y);
        compare(m.fake.toggled.join(), "Sets:closed");
        const solo = at(m.list, "Solo", 0.5);
        mouseClick(m.list, solo.x, solo.y);
        compare(m.list.picked.join(), "3:Solo");
        compare(m.list.moves.length, 0);
    }

    function test_aDragPicksAndTogglesNothing() {
        const m = makeList();
        dragDrop(m.list, "Sets", "Solo", 0.9);
        compare(m.fake.toggled.length, 0);
        compare(m.list.picked.length, 0);
    }

    // ---- Staged moves and new folders, before Save ----

    function test_aStagedMoveShowsTheRowInItsNewPlaceBeforeSave() {
        const m = makeList();
        m.list.treeEdits = [{kind: "move", titles: ["Solo"], parent: ["Sets"], before: "Peak"}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Solo|Sets/Peak|Crate|Crate/Inner|Empty");
        const solo = row(m.list, "Solo");
        compare(solo.depth, 1);
        compare(solo.label, "Solo");
        verify(solo.pendingMove);
        verify(!row(m.list, "Sets/Peak").pendingMove);
        // It is still the playlist the rest of the page knows by that name.
        compare(solo.playlist, "Solo");
        compare(solo.count, 1);
    }

    function test_aStagedFolderMoveTakesItsRowsAlong() {
        const m = makeList();
        m.list.treeEdits = [{kind: "move", titles: ["Crate"], parent: ["Sets"], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Crate|Crate/Inner|Solo|Empty");
        compare(row(m.list, "Crate").depth, 1);
        compare(row(m.list, "Crate/Inner").depth, 2);
    }

    function test_aStagedMoveToTheTopLevelAndAReorderShow() {
        const m = makeList();
        m.list.treeEdits = [{kind: "move", titles: ["Sets", "Peak"], parent: [], before: "Solo"},
                            {kind: "move", titles: ["Empty"], parent: [], before: "Sets"}];
        compare(names(m.list), "All tracks|Empty|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner");
        compare(row(m.list, "Sets/Peak").depth, 0);
        compare(row(m.list, "Sets/Peak").label, "Peak");
    }

    function test_aStagedNewFolderShowsLastAndCanBeDroppedOn() {
        const m = makeList();
        m.list.treeEdits = [{kind: "folder", name: "Fresh"}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty|Fresh");
        const fresh = row(m.list, "Fresh");
        verify(fresh.isFolder);
        verify(fresh.pendingNew);
        compare(fresh.depth, 0);
        dragDrop(m.list, "Solo", "Fresh", 0.5);
        compare(m.list.moves.join(), "Solo > Fresh > ");
    }

    function test_aMoveIntoAFolderStagedAfterItsCreation() {
        const m = makeList();
        m.list.treeEdits = [{kind: "folder", name: "Fresh"},
                            {kind: "move", titles: ["Solo"], parent: ["Fresh"], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Crate|Crate/Inner|Empty|Fresh|Solo");
        compare(row(m.list, "Solo").depth, 1);
    }

    function test_noStagedEditsLeaveTheRowsAsTheyAre() {
        const m = makeList();
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        verify(!row(m.list, "Solo").pendingMove);
        m.list.treeEdits = [{kind: "move", titles: ["Gone"], parent: [], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
    }
}
