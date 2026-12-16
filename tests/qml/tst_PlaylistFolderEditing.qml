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
// Against a stand-in controller, and a moved row dragged again against the
// real one; the page's own wiring is in tst_ScanPage.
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
            // Like the page: the move is staged later (after a lookup), and
            // shows among treeEdits; refuseMoves stands for a refusal.
            property bool refuseMoves: false
            onTreeMoveRequested: (titles, parentTitles, before) => {
                moves = moves.concat([titles.join("/") + " > " + parentTitles.join("/") + " > " + before]);
                if (!refuseMoves) {
                    Qt.callLater(() => treeEdits = treeEdits.concat(
                        [{kind: "move", titles: titles, parent: parentTitles, before: before}]));
                }
            }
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

    // Every row has come to rest: the gap's shift is animated, and a point
    // on a row is read where the row is shown.
    function settled(list) {
        for (const item of list.contentItem.children) {
            if (item.transform !== undefined && item.transform.length > 0
                    && item.transform[0].y !== list.gapShiftFor(item.y)) {
                return false;
            }
        }
        return true;
    }

    // To a place on a row, as the pointer would be moved: the gap a move
    // opens moves the rows, so it moves on until the place stays on that row.
    function dragTo(list, name, f) {
        for (let i = 0; i < 4; ++i) {
            tryVerify(() => settled(list), 2000, "rows at rest");
            const p = at(list, name, f);
            mouseMove(list, p.x, p.y - 4, 20, Qt.LeftButton);
            mouseMove(list, p.x, p.y, 20, Qt.LeftButton);
            tryVerify(() => settled(list), 2000, "rows at rest");
            const q = at(list, name, f);
            if (Math.abs(q.y - p.y) < 1) {
                return;
            }
        }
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
        verify(!findChild(m.list, "playlistDropGhost").visible, "no ghost row for a folder");
        drop(m.list);
        compare(m.list.moves.join(), "Solo > Sets > ");
        verify(!row(m.list, "Sets").moveDropTarget);
    }

    function test_aClosedFolderTakesItAndOpens() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        dragDrop(m.list, "Solo", "Sets", 0.5);
        compare(m.list.moves.join(), "Solo > Sets > ");
        // Once staged.
        tryVerify(() => m.fake.collapsedPlaylistFolders.length === 0, 2000, "the folder opens");
    }

    function test_aClosedFolderStaysClosedWhenTheMoveIsRefused() {
        const m = makeList({refuseMoves: true});
        m.fake.collapsedPlaylistFolders = ["Sets"];
        dragDrop(m.list, "Solo", "Sets", 0.5);
        compare(m.list.moves.join(), "Solo > Sets > ");
        wait(50);
        compare(m.fake.collapsedPlaylistFolders.join(), "Sets");
        compare(m.fake.toggled.length, 0);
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
        const ghost = findChild(m.list, "playlistDropGhost");
        verify(ghost.visible, "a ghost row");
        // Where Peak was, Peak a row lower, at the depth of the folder.
        const peak = row(m.list, "Sets/Peak");
        tryVerify(() => Math.abs(ghost.y - peak.y) <= 2, 2000);
        compare(ghost.depth, 1);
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

    // Below the rows, past an open folder that is last at the top level:
    // last at the top level, not last in that folder.
    function test_droppedBelowTheRowsItGoesLastAtTheTopLevel() {
        const m = makeList();
        m.fake.playlistTreeRows = [node("Solo", 0, false, true), node("Sets", 0, true, false),
                                   node("Sets/Warmup", 1, false, true), node("Sets/Peak", 1, false, true)];
        waitForRendering(m.list);
        const below = at(m.list, "Sets/Peak", 1);
        dragStart(m.list, "Sets/Warmup");
        mouseMove(m.list, below.x, below.y + 4, 20, Qt.LeftButton);
        mouseMove(m.list, below.x, below.y + 10, 20, Qt.LeftButton);
        const ghost = findChild(m.list, "playlistDropGhost");
        verify(ghost.visible, "a ghost row");
        compare(ghost.depth, 0, "at the top level");
        drop(m.list);
        compare(m.list.moves.join(), "Sets/Warmup >  > ");
        // Now last at the top level: there already.
        // The rows are made again once it is staged: asked afresh.
        tryVerify(() => m.list.treeRowByPath.get("Sets/Warmup").depth === 0, 2000, "staged");
        dragStart(m.list, "Sets/Warmup");
        mouseMove(m.list, below.x, below.y + 4, 20, Qt.LeftButton);
        mouseMove(m.list, below.x, below.y + 10, 20, Qt.LeftButton);
        drop(m.list);
        compare(m.list.moves.length, 1);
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
        verify(!findChild(m.list, "playlistDropGhost").visible);
        drop(m.list);
        compare(m.list.moves.length, 0);
    }

    // The ghost row: where a drop would land, shown like the track list's gap.
    function test_aGhostRowOpensWhereTheDragWouldLandAndPushesTheRowsBelow() {
        const m = makeList();
        const ghost = findChild(m.list, "playlistDropGhost");
        verify(!ghost.visible);
        const peak = row(m.list, "Sets/Peak");
        const peakY = peak.y;
        const soloY = row(m.list, "Solo").y;
        dragStart(m.list, "Solo");
        dragTo(m.list, "Sets/Peak", 0.2);
        verify(ghost.visible);
        compare(ghost.depth, 1);
        compare(ghost.height, peak.height);
        compare(ghost.width, m.list.width);
        compare(findChild(ghost, "playlistDropGhostName").text, "Solo");
        verify(!ghost.enabled, "no mouse input");
        compare(ghost.y, peakY);
        // Peak and every row after it sit a row lower; the rows above stay.
        tryVerify(() => peak.mapToItem(m.list.contentItem, 0, 0).y === peakY + ghost.height, 2000);
        tryVerify(() => row(m.list, "Empty").transform[0].y === ghost.height, 2000);
        compare(row(m.list, "Sets/Warmup").transform[0].y, 0);
        // The rows themselves did not move: the list does not jump.
        compare(peak.y, peakY);
        compare(row(m.list, "Solo").y, soloY);
        compare(m.list.contentY, 0);
        // Staged exactly as before.
        drop(m.list);
        verify(!ghost.visible, "gone on drop");
        compare(m.list.moves.join(), "Solo > Sets > Peak");
        tryVerify(() => row(m.list, "Sets/Peak").transform[0].y === 0, 2000);
    }

    function test_aGhostRowShowsAtTheEndOnTheTopLevelBelowTheLastRow() {
        const m = makeList();
        const ghost = findChild(m.list, "playlistDropGhost");
        dragStart(m.list, "Sets/Warmup");
        dragTo(m.list, "Empty", 0.9);
        verify(ghost.visible);
        compare(ghost.depth, 0);
        const empty = row(m.list, "Empty");
        compare(ghost.y, empty.y + empty.height);
        drop(m.list);
        verify(!ghost.visible);
        compare(m.list.moves.join(), "Sets/Warmup >  > ");
    }

    function test_aFolderDropShowsNoGhostRowOnlyTheOutline() {
        const m = makeList();
        dragStart(m.list, "Solo");
        dragTo(m.list, "Crate", 0.5);
        verify(!findChild(m.list, "playlistDropGhost").visible);
        verify(row(m.list, "Crate").moveDropTarget);
        compare(row(m.list, "Empty").transform[0].y, 0);
        drop(m.list);
    }

    function test_noGhostRowWhereADropIsNotPossible() {
        const m = makeList();
        const ghost = findChild(m.list, "playlistDropGhost");
        dragStart(m.list, "Sets");
        dragTo(m.list, "Sets/Warmup", 0.5);
        verify(!ghost.visible, "a folder into its own subtree");
        dragTo(m.list, "Sets", 0.2);
        verify(!ghost.visible, "onto itself");
        dragTo(m.list, "Crate", 0.2);
        verify(ghost.visible, "a possible place shows one");
        dragTo(m.list, "All tracks", 0.5);
        verify(!ghost.visible, "no tree row");
        drop(m.list);
        compare(m.list.moves.length, 0);
    }

    function test_theGhostRowGoesWhenTheDragIsCancelledOrLeavesTheList() {
        const m = makeList();
        const ghost = findChild(m.list, "playlistDropGhost");
        dragStart(m.list, "Solo");
        dragTo(m.list, "Sets", 0.2);
        verify(ghost.visible);
        keyClick(Qt.Key_Escape);
        verify(!ghost.visible, "Escape");
        verify(!m.list.rowDragging);
        drop(m.list);
        compare(m.list.moves.length, 0);
        dragStart(m.list, "Solo");
        dragTo(m.list, "Sets", 0.2);
        verify(ghost.visible);
        mouseMove(m.list, m.list.width + 40, 100, 20, Qt.LeftButton);
        verify(!ghost.visible, "left the list");
        drop(m.list);
        compare(m.list.moves.length, 0);
        verify(!m.list.rowDragging);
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

    // Held over a folder still to be made, a dragged playlist or folder
    // marks it with the accent outline, as a saved folder is marked, and
    // the drop asks for the move into it.
    function heldOverAndDropped(list, from, onto, expected) {
        const before = list.moves.length;
        dragStart(list, from);
        dragTo(list, onto, 0.5);
        tryVerify(() => row(list, onto).moveDropTarget, 2000, from + " held over " + onto + " marks it");
        drop(list);
        tryVerify(() => !row(list, onto).moveDropTarget, 2000, "the mark goes with the drop");
        compare(list.moves.slice(before).join(), expected);
    }
    function test_aStagedNewFolderIsMarkedWhenARowIsHeldOverIt() {
        for (const from of ["Solo", "Empty", "Sets"]) {
            const m = makeList({refuseMoves: true});
            m.list.treeEdits = [{kind: "folder", name: "Fresh"}];
            heldOverAndDropped(m.list, from, "Fresh", from + " > Fresh > ");
        }
    }
    function test_aStagedNewFolderInAFolderIsMarkedWhenARowIsHeldOverIt() {
        for (const from of ["Solo", "Empty", "Crate"]) {
            const m = makeList({refuseMoves: true});
            m.list.treeEdits = [{kind: "folder", name: "Fresh", parent: ["Sets"]}];
            heldOverAndDropped(m.list, from, "Sets/Fresh", from + " > Sets/Fresh > ");
        }
    }

    // A list just as tall as its rows, as on a stick with many playlists
    // scrolled to the end: the new folder is the last row, at the very
    // bottom. A row walked down onto it from the row above still marks it,
    // and the drop asks for the move into it.
    function test_aNewFolderLastInAFullListIsMarkedWhenARowIsWalkedOntoIt() {
        for (const parent of [[], ["Crate"]]) {
            for (const from of ["Solo", "Sets"]) {
                const m = makeList({refuseMoves: true});
                m.list.treeEdits = [{kind: "folder", name: "Fresh", parent: parent}];
                const onto = parent.concat(["Fresh"]).join("/");
                if (parent.length > 0) {
                    // Last in its folder, the folder last of all.
                    m.list.treeEdits = m.list.treeEdits.concat(
                        [{kind: "move", titles: ["Empty"], parent: [], before: "Crate"}]);
                }
                compare(m.list.model[m.list.model.length - 1], onto, onto + " is the last row");
                const target = row(m.list, onto);
                m.list.height = target.y + target.height;
                waitForRendering(m.list);
                dragStart(m.list, from);
                // Down from the middle of the row above, a few pixels a step.
                const above = m.list.model[m.list.model.length - 2];
                let y = at(m.list, above, 0.5).y;
                for (let i = 0; i < 40 && !target.moveDropTarget; ++i) {
                    y = Math.min(y + 3, m.list.height - 1);
                    mouseMove(m.list, 120, y, 15, Qt.LeftButton);
                    tryVerify(() => settled(m.list), 2000, "rows at rest");
                }
                verify(target.moveDropTarget, from + " walked onto " + onto + " marks it; plan "
                       + JSON.stringify(m.list.dropPlan));
                drop(m.list);
                compare(m.list.moves.join(), from + " > " + onto + " > ");
            }
        }
    }

    // A track dragged in from the track list (the page's drag card) is
    // taken by playlists only: no folder lights up under it, a saved one,
    // one still to be made, or one still to be made inside a folder.
    Component {
        id: trackCardComponent
        Rectangle {
            width: 40
            height: 10
            property string sourceId: "1"
            Drag.keys: ["seabass/track"]
            Drag.hotSpot.x: 20
            Drag.hotSpot.y: 5
        }
    }
    function test_aTrackHeldOverAFolderMarksNoFolder() {
        const m = makeList({trackDropsEnabled: true});
        m.list.treeEdits = [{kind: "folder", name: "Fresh"}, {kind: "folder", name: "Fresh", parent: ["Sets"]}];
        const card = createTemporaryObject(trackCardComponent, testCase);
        const holdOver = name => {
            const r = row(m.list, name);
            const p = r.mapToItem(testCase, r.width / 2, r.height / 2);
            card.Drag.active = false;
            card.x = p.x - 20;
            card.y = p.y - 5;
            card.Drag.active = true;
            wait(50);
            return r;
        };
        // The card does light up a playlist: the drag is a real one.
        tryVerify(() => holdOver("Solo").dropTarget, 2000, "a playlist takes the track");
        for (const name of ["Sets", "Empty", "Fresh", "Sets/Fresh"]) {
            const r = holdOver(name);
            verify(!r.dropTarget, name + " takes no track");
            verify(!r.moveDropTarget, name + " is not marked for a move");
            compare(r.border.width, 0, name + " wears no outline");
        }
        card.Drag.active = false;
    }

    // A folder made inside a folder: last there, one level in, and the
    // folder it goes into opens so it is seen.
    function test_aStagedNewFolderInAFolderShowsLastThereAndOpensIt() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        compare(names(m.list), "All tracks|Sets|Solo|Crate|Crate/Inner|Empty");
        m.list.treeEdits = [{kind: "folder", name: "Fresh", parent: ["Sets"]}];
        tryCompare(m.fake, "collapsedPlaylistFolders", [], 2000, "Sets opens");
        compare(m.fake.toggled.join(), "Sets:open");
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Sets/Fresh|Solo|Crate|Crate/Inner|Empty");
        const fresh = row(m.list, "Sets/Fresh");
        verify(fresh.isFolder);
        verify(fresh.pendingNew);
        compare(fresh.depth, 1);
        compare(fresh.label, "Fresh");
        // Seen once: closed again by the user, it stays closed.
        m.fake.setPlaylistFolderCollapsed("Sets", true);
        m.list.treeEdits = m.list.treeEdits.concat([{kind: "move", titles: ["Solo"], parent: ["Crate"], before: ""}]);
        compare(m.fake.collapsedPlaylistFolders.join(), "Sets");
        // Deeper: a folder made in a staged folder.
        m.fake.setPlaylistFolderCollapsed("Sets", false);
        m.list.treeEdits = [{kind: "folder", name: "Fresh", parent: ["Sets"]},
                            {kind: "folder", name: "Deep", parent: ["Sets", "Fresh"]}];
        compare(names(m.list),
                "All tracks|Sets|Sets/Warmup|Sets/Peak|Sets/Fresh|Sets/Fresh/Deep|Solo|Crate|Crate/Inner|Empty");
        compare(row(m.list, "Sets/Fresh/Deep").depth, 2);
    }

    function test_aStagedNewFolderInAFolderThatIsGoneIsNotShown() {
        const m = makeList();
        m.list.treeEdits = [{kind: "folder", name: "Fresh", parent: ["Gone"]}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        compare(m.fake.toggled.length, 0);
    }

    function test_aMoveIntoAFolderStagedAfterItsCreation() {
        const m = makeList();
        m.list.treeEdits = [{kind: "folder", name: "Fresh"},
                            {kind: "move", titles: ["Solo"], parent: ["Fresh"], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Crate|Crate/Inner|Empty|Fresh|Solo");
        compare(row(m.list, "Solo").depth, 1);
    }

    // ---- Against the real playlist edit controller, on a stick copy ----

    // tests/qml/ -> tests/fixtures/anonymized_library.
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: realEditsComponent
        PlaylistEditController {}
    }
    // Wired like the page: a drag asks the controller, the rows show what
    // it has staged.
    Component {
        id: realListComponent
        PlaylistListView {
            id: realList
            width: 300
            height: 400
            canCreate: true
            treeDragEnabled: true
            property var edits: null
            property string pioneer: ""
            property string engine: ""
            treeEdits: edits !== null && edits.pendingRevision >= 0 ? edits.stagedTreeEdits() : []
            onTreeMoveRequested: (titles, parentTitles, before) => edits.movePlaylist(pioneer, engine, titles,
                                                                                      parentTitles, before)
        }
    }

    // A row moved and not saved yet is dragged again, into and out of a
    // folder that is still to be made, by the pointer like a user: every
    // move is staged, none refused, and the rows follow each one.
    function test_aMovedRowIsDraggedAgainBeforeSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Crate"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Picked", 0, false, true)], playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Picked|Crate");
        const moved = (depth, count) => {
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
            tryCompare(session, "pendingCount", count, 5000);
            tryVerify(() => list.treeRowByPath.get("Picked").depth === depth, 2000, "at depth " + depth);
            verify(row(list, "Picked").pendingMove);
            compare(row(list, "Picked").depth, depth);
        };
        dragDrop(list, "Picked", "Crate", 0.5);
        moved(1, 2);
        // Moved, and dragged again: out of the folder, before it.
        dragDrop(list, "Picked", "Crate", 0.1);
        moved(0, 3);
        compare(names(list), "All tracks|Picked|Crate");
        // And back in.
        dragDrop(list, "Picked", "Crate", 0.5);
        moved(1, 4);
        compare(names(list), "All tracks|Crate|Picked");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Crate", "Picked>Crate", "Crate/Picked>", "Picked>Crate"]));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A saved folder and a playlist dragged onto a folder made in this
    // session and not saved yet, wired like the page: the new folder is
    // marked while each is held over it, and each drop is staged.
    function test_aSavedFolderAndAPlaylistAreDroppedOnANewFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Box", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Box", "onelibrary"));
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Picked", 0, false, true)],
            playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Picked|Fresh");
        const heldOver = (from, count) => {
            dragStart(list, from);
            dragTo(list, "Fresh", 0.5);
            tryVerify(() => row(list, "Fresh").moveDropTarget, 2000, from + " held over Fresh marks it");
            drop(list);
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
            tryCompare(session, "pendingCount", count, 5000);
            tryVerify(() => list.treeRowByPath.get(from).depth === 1, 2000, from + " is in Fresh");
        };
        heldOver("Box", 2);
        heldOver("Picked", 3);
        compare(names(list), "All tracks|Fresh|Box|Picked");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Fresh", "Box>Fresh", "Picked>Fresh"]));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Two Engine playlists spelling "AC/DC" (one named so, one "DC" in a
    // folder "AC"): a move of that path, or into it, would have to guess
    // which one, so it is refused when asked, as a delete is, and nothing
    // is staged to fail at Save.
    function test_aMoveOfOrIntoATwiceSpelledPathIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary", "engine"], 1).length, 1);
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC"), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const refused = (titles, parent) => {
            edits.movePlaylist(pioneer, engine, titles, parent, "");
            tryCompare(edits, "busy", false, 60000);
            verify(edits.errorMessage.indexOf("More than one playlist is called \"AC/DC\" (in Engine)") === 0,
                   edits.errorMessage);
            compare(session.pendingCount, 0);
        };
        refused(["AC", "DC"], []);
        refused(["Picked"], ["AC", "DC"]);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }

    // createFolder with the folder it goes into: staged there, named at
    // that level (the same name at the top level and inside is no clash,
    // twice at one level is), in a folder that is itself only staged, and
    // kept over a crash with its parent, as a batch kept before folders
    // had one comes back at the top level.
    function test_aFolderIsCreatedInAFolderAndKeptOverACrash() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const created = (name, parent) => {
            verify(edits.createFolder(pioneer, engine, name, parent), edits.errorMessage);
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
        };
        const folders = () => JSON.stringify(edits.stagedTreeEdits().filter(e => e.kind === "folder")
                                             .map(e => e.parent.concat([e.name]).join("/")));
        // Nothing goes inside a playlist: asked at once while no other
        // tree edit waits (with one waiting, Save asks over the tree it
        // leaves).
        edits.createFolder(pioneer, engine, "Inside", ["Picked"]);
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("\"Picked\"") >= 0, "nothing goes inside a playlist: " + edits.errorMessage);
        compare(session.pendingCount, 0);
        created("Crate", []);
        created("Inner", ["Crate"]);
        created("Inner", []);
        compare(folders(), JSON.stringify(["Crate", "Crate/Inner", "Inner"]));
        compare(session.pendingCount, 3);
        verify(!edits.createFolder(pioneer, engine, "Inner", ["Crate"]), "twice in one folder");
        compare(edits.errorMessage.indexOf("The folder \"Inner\" is already waiting to be created in \"Crate\"."), 0,
                edits.errorMessage);

        // Kept over a crash, parent and all; a hand-written old batch
        // entry without one comes back at the top level.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 3);
        const old = Object.assign({}, batch.edits[0]);
        old.playlist = "Older";
        delete old.title;
        batch.edits.push(old);
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([4, 4]), JSON.stringify(refusals));
        compare(folders(), JSON.stringify(["Crate", "Crate/Inner", "Inner", "Older"]));
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder staged for deletion shows as a playlist staged for
    // deletion does; a new one never does.
    function test_aFolderStagedForDeletionIsMarked() {
        const m = makeList();
        verify(!row(m.list, "Empty").pendingDelete);
        m.list.isFolderPendingDelete = path => path === "Empty" || path === "Sets";
        m.list.pendingRevision++;
        tryVerify(() => row(m.list, "Empty").pendingDelete, 2000, "Empty is marked");
        verify(row(m.list, "Sets").pendingDelete);
        verify(!row(m.list, "Solo").pendingDelete);
        m.list.treeEdits = [{kind: "folder", name: "Fresh"}];
        m.list.isFolderPendingDelete = path => true;
        m.list.pendingRevision++;
        verify(!row(m.list, "Fresh").pendingDelete, "a new folder is taken back, never marked");
    }

    // Wait for the controller's lookup, then what it said.
    function settledEdits(edits) {
        tryCompare(edits, "busy", false, 60000);
        return edits.errorMessage;
    }

    function saved(session) {
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error ?? "", "", JSON.stringify(summary));
        compare(session.pendingCount, 0);
    }

    function undone(session) {
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.undoLastSave();
        tryVerify(() => summary !== null, 120000, "the undo finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error ?? "", "", JSON.stringify(summary));
    }

    // What planFolderDelete reads now: the plan, or null with errorMessage.
    function plannedDelete(edits, pioneer, engine, titles) {
        const spy = signalSpy.createObject(testCase, {target: edits, signalName: "folderDeletePlanned"});
        const asked = edits.planFolderDelete(pioneer, engine, titles);
        settledEdits(edits);
        const plan = asked && spy.count === 1 ? spy.signalArguments[0][0] : null;
        spy.destroy();
        return plan;
    }

    // A folder with a playlist in all three libraries, saved: the
    // playlist's move into it waits, and the delete is refused (in
    // either order); asked, it says what goes; staged, the folder and
    // the playlist wait, Keep takes both back, a delete agreed for fewer
    // playlists than it holds is refused; kept over a crash; saved, the
    // folder is gone, and Undo Last Save brings it back with its
    // playlist.
    function test_aFolderWithAPlaylistIsDeletedKeptAndUndone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        compare(stickFixture.plantPlaylist(stick, "Picked", all, 1).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Other", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Box"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);

        // A move into it waits: the delete is refused.
        verify(edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        compare(plannedDelete(edits, pioneer, engine, ["Box"]), null);
        verify(edits.errorMessage.indexOf("\"Box\"") >= 0, edits.errorMessage);
        compare(session.pendingCount, 1);
        session.discard();
        compare(session.pendingCount, 0);

        const plan = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(plan !== null, edits.errorMessage);
        compare(JSON.stringify([plan.name, plan.titles, plan.playlists, plan.subfolders]),
                JSON.stringify(["Box", ["Box"], 1, 0]));
        compare(session.pendingCount, 0, "asking stages nothing");
        verify(edits.deleteFolder(pioneer, engine, ["Box"], 1), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        verify(edits.isFolderDeleteStaged("Box"));
        verify(edits.isPlaylistStaged("Box/Picked"));

        // Staged: no move into it or out of it.
        edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], "");
        verify(settledEdits(edits).indexOf("the folder \"Box\" waits to be deleted") >= 0, edits.errorMessage);
        edits.movePlaylist(pioneer, engine, ["Box", "Picked"], [], "");
        verify(settledEdits(edits).length > 0, "a playlist of a folder staged to go does not move out");
        compare(session.pendingCount, 2);

        // Keep takes all of it back; agreed for none, it is refused.
        edits.keepFolder("Box");
        compare(session.pendingCount, 0);
        verify(!edits.isFolderDeleteStaged("Box"));
        verify(!edits.isPlaylistStaged("Box/Picked"));
        edits.deleteFolder(pioneer, engine, ["Box"], 0);
        verify(settledEdits(edits).indexOf("holds more playlists now") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);

        // Kept over a crash.
        verify(edits.deleteFolder(pioneer, engine, ["Box"], 1), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        const file = edits.leftOverEditsFile(pioneer, engine);
        compare(JSON.parse(stickFixture.readText(file)).edits.length, 1, "one call staged it all");
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        compare(session.pendingCount, 2);
        verify(edits.isFolderDeleteStaged("Box"));

        // Saved: gone. Undone: back, with its playlist.
        saved(session);
        compare(plannedDelete(edits, pioneer, engine, ["Box"]), null);
        verify(edits.errorMessage.indexOf("No library on the stick has a folder \"Box\"") === 0, edits.errorMessage);
        verify(session.canUndo);
        undone(session);
        const back = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(back !== null, edits.errorMessage);
        compare(back.playlists, 1);
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // An empty saved folder is staged without a plan to agree to, and
    // saved; a new folder taken back takes this page's moves into it.
    function test_anEmptyFolderGoesAndANewOneIsTakenBackWithItsMoves() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary", "engine"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Fresh"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        verify(edits.dropNewFolder("Fresh"), edits.errorMessage);
        compare(session.pendingCount, 0, "the move into it went with it");
        compare(edits.stagedTreeEdits().length, 0);

        verify(edits.createFolder(pioneer, engine, "Empty"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const plan = plannedDelete(edits, pioneer, engine, ["Empty"]);
        verify(plan !== null, edits.errorMessage);
        compare(JSON.stringify([plan.playlists, plan.subfolders]), JSON.stringify([0, 0]));
        verify(edits.deleteFolder(pioneer, engine, ["Empty"], 0), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        verify(edits.isFolderDeleteStaged("Empty"));
        saved(session);
        compare(plannedDelete(edits, pioneer, engine, ["Empty"]), null);
        verify(edits.errorMessage.indexOf("No library on the stick has a folder \"Empty\"") === 0, edits.errorMessage);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // An Engine row of a folder's name that lists tracks is never taken
    // along as the folder: a rekordbox folder over an Engine playlist
    // with tracks, and an Engine row holding tracks and a playlist, are
    // refused when asked, and nothing is staged.
    function test_aFolderOverAnEngineTrackListIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Grown", "rekordbox"));
        verify(stickFixture.fillEnginePlaylist(stick, "Grown", 2) > 0, "Engine's Grown lists tracks");
        verify(stickFixture.plantFolder(stick, "Both Ways", "engine"));
        verify(stickFixture.fillEnginePlaylist(stick, "Both Ways", 2) > 0, "Engine's Both Ways lists tracks");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);

        compare(plannedDelete(edits, pioneer, engine, ["Grown"]), null);
        verify(edits.errorMessage.indexOf("\"Grown\" is a folder in rekordbox but a playlist with tracks in Engine")
               === 0, edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Grown"], 0);
        verify(settledEdits(edits).indexOf("a playlist with tracks in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);

        compare(plannedDelete(edits, pioneer, engine, ["Both Ways"]), null);
        verify(edits.errorMessage.indexOf("\"Both Ways\" holds tracks as well as playlists in Engine") === 0,
               edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Both Ways"], 1);
        verify(settledEdits(edits).indexOf("holds tracks as well as playlists in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A new folder inside a folder that one library on the stick lacks
    // is refused when asked: Save could not make it everywhere.
    function test_aNewFolderInAFolderOneLibraryLacksIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Only Here", "rekordbox"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createFolder(pioneer, engine, "Inner", ["Only Here"]);
        const said = settledEdits(edits);
        verify(said.indexOf("\"Only Here\" is a folder in rekordbox but there is no \"Only Here\" in OneLibrary and "
                            + "Engine") === 0, said);
        compare(session.pendingCount, 0, "nothing is staged");
        compare(edits.stagedTreeEdits().length, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    function test_noStagedEditsLeaveTheRowsAsTheyAre() {
        const m = makeList();
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        verify(!row(m.list, "Solo").pendingMove);
        m.list.treeEdits = [{kind: "move", titles: ["Gone"], parent: [], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
    }
}
