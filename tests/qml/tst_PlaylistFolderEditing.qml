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
// A drop within a folder, or between rows of another, asks for that
// folder's new order (#384), saved in every library on a stick copy.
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
            property var folderDrops: []
            property int folderAsks: 0
            onPlaylistPicked: (index, name) => picked = picked.concat([index + ":" + name])
            onNewFolderRequested: folderAsks++
            // Like the page: the drop asks for a name, then both edits are
            // staged (the new folder, and the move into it).
            onNewFolderDropRequested: (titles, parentTitles) => {
                folderDrops = folderDrops.concat([titles.join("/") + " > " + parentTitles.join("/")]);
                Qt.callLater(() => treeEdits = treeEdits.concat(
                    [{kind: "folder", name: "Fresh", parent: parentTitles},
                     {kind: "move", titles: titles, parent: parentTitles.concat(["Fresh"]), before: ""}]));
            }
            // Like the page: the move is staged later (after a lookup), and
            // shows among treeEdits; refuseMoves stands for a refusal.
            property bool refuseMoves: false
            onTreeMoveRequested: (titles, parentTitles, before) => {
                moves = moves.concat([titles.join("/") + " > " + parentTitles.join("/") + " > " + before]);
                asks = asks.concat(["move"]);
                if (!refuseMoves) {
                    Qt.callLater(() => treeEdits = treeEdits.concat(
                        [{kind: "move", titles: titles, parent: parentTitles, before: before}]));
                }
            }
            // A drop within its own folder asks for that folder's new order
            // (#384), one between rows of another for the move and that
            // order. Noted in `moves` as the place it lands, before the
            // child after it in the order, and in `asks` by kind.
            property var asks: []
            property var orders: []
            function after(order, title) {
                const at = order.indexOf(title);
                return at >= 0 && at + 1 < order.length ? order[at + 1] : "";
            }
            onTreeOrderRequested: (parentTitles, order, dragged) => {
                moves = moves.concat([parentTitles.concat([dragged]).join("/") + " > " + parentTitles.join("/")
                                      + " > " + after(order, dragged)]);
                asks = asks.concat(["order"]);
                orders = orders.concat([order.join(",")]);
                if (!refuseMoves) {
                    Qt.callLater(() => treeEdits = treeEdits.concat(
                        [{kind: "order", parent: parentTitles, order: order, dragged: dragged}]));
                }
            }
            onTreeMoveInOrderRequested: (titles, parentTitles, order) => {
                const dragged = titles[titles.length - 1];
                moves = moves.concat([titles.join("/") + " > " + parentTitles.join("/") + " > " + after(order, dragged)]);
                asks = asks.concat(["move-in-order"]);
                orders = orders.concat([order.join(",")]);
                if (!refuseMoves) {
                    Qt.callLater(() => treeEdits = treeEdits.concat(
                        [{kind: "move", titles: titles, parent: parentTitles, before: ""},
                         {kind: "order", parent: parentTitles, order: order, dragged: dragged}]));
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

    // Above the last row: in the gap that opens there, and on the upper
    // half of that row where the gap has pushed it, past where the rows end
    // without a gap. Its lower half is still "last", and "New Folder..."
    // is still reached from there.
    function test_droppedAboveTheLastRowItGoesBeforeIt() {
        const rows = [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                      node("Solo", 0, false, true)];
        for (const onTheRow of [false, true]) {
            const m = makeList();
            m.fake.playlistTreeRows = rows;
            waitForRendering(m.list);
            dragStart(m.list, "Box/A");
            const p = at(m.list, "Solo", 0.2);
            mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
            tryVerify(() => settled(m.list), 2000, "rows at rest");
            compare(m.list.dropPlan.before, "Solo", "the gap opens above Solo");
            if (onTheRow) {
                const q = at(m.list, "Solo", 0.2);
                verify(q.y > p.y + 1, "the gap pushed Solo down");
                mouseMove(m.list, q.x, q.y, 20, Qt.LeftButton);
                tryVerify(() => settled(m.list), 2000, "rows at rest");
                compare(m.list.dropPlan.before, "Solo", "over Solo's upper half the gap stays above it");
            }
            drop(m.list);
            compare(m.list.moves.join(), "Box/A >  > Solo");
        }

        const m = makeList();
        m.fake.playlistTreeRows = rows;
        waitForRendering(m.list);
        dragStart(m.list, "Box/A");
        const p = at(m.list, "Solo", 0.2);
        mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
        tryVerify(() => settled(m.list), 2000, "rows at rest");
        const low = at(m.list, "Solo", 0.8);
        mouseMove(m.list, low.x, low.y, 20, Qt.LeftButton);
        tryVerify(() => settled(m.list), 2000, "rows at rest");
        verify(m.list.dropPlan !== null && m.list.dropPlan.before === "", "over Solo's lower half it goes last");
        const f = newFolderPoint(m.list);
        mouseMove(m.list, f.x, f.y, 20, Qt.LeftButton);
        verify(m.list.dropPlan !== null && m.list.dropPlan.intoNewFolder === true, "New Folder... is reached");
        drop(m.list);
        compare(m.list.folderDrops.length, 1);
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

    // #384: a drop among the rows of its own folder asks for that folder's
    // new order, the children's titles as they stand after the drop.
    function test_aDropWithinItsFolderAsksForThatFoldersNewOrder() {
        const m = makeList();
        dragDrop(m.list, "Sets/Peak", "Sets/Warmup", 0.2);
        compare(m.list.asks.join(), "order");
        compare(m.list.orders.join("|"), "Peak,Warmup");
        tryVerify(() => names(m.list) === "All tracks|Sets|Sets/Peak|Sets/Warmup|Solo|Crate|Crate/Inner|Empty", 2000,
                  "shown in the new order: " + names(m.list));
        verify(row(m.list, "Sets/Peak").pendingMove, "the row dragged is marked moved");
        verify(!row(m.list, "Sets/Warmup").pendingMove);
        // At the top level the same: Empty before Solo.
        dragDrop(m.list, "Empty", "Solo", 0.2);
        compare(m.list.asks.join(), "order,order");
        compare(m.list.orders[1], "Sets,Empty,Solo,Crate");
    }

    // A drop between two rows of another folder asks for the move and that
    // folder's new order in one.
    function test_aDropBetweenRowsOfAnotherFolderAsksForTheMoveAndItsOrder() {
        const m = makeList();
        dragDrop(m.list, "Solo", "Sets/Peak", 0.2);
        compare(m.list.asks.join(), "move-in-order");
        compare(m.list.orders.join("|"), "Warmup,Solo,Peak");
        tryVerify(() => names(m.list) === "All tracks|Sets|Sets/Warmup|Solo|Sets/Peak|Crate|Crate/Inner|Empty", 2000,
                  "shown where it lands: " + names(m.list));
        compare(row(m.list, "Solo").depth, 1);
        // On a folder's middle it is still a move, last.
        dragDrop(m.list, "Crate/Inner", "Empty", 0.5);
        compare(m.list.asks.join(), "move-in-order,move");
    }

    // A staged order sorts the folder's rows as Save sorts each library's:
    // a child the order lacks stays right after the one it followed, and
    // a title the folder lacks changes nothing.
    function test_aStagedOrderSortsTheRowsAsSaveDoes() {
        const m = makeList();
        m.list.treeEdits = [{kind: "order", parent: ["Sets"], order: ["Peak", "Gone", "Warmup"], dragged: "Peak"},
                            {kind: "order", parent: [], order: ["Crate", "Sets"], dragged: "Crate"}];
        compare(names(m.list), "All tracks|Crate|Crate/Inner|Empty|Sets|Sets/Peak|Sets/Warmup|Solo");
        verify(row(m.list, "Crate").pendingMove && row(m.list, "Sets/Peak").pendingMove);
        verify(!row(m.list, "Solo").pendingMove && !row(m.list, "Empty").pendingMove);
        compare(row(m.list, "Sets/Peak").depth, 1);
        compare(JSON.stringify(m.list.orderFollowing(["a", "b", "c"], ["x", "c", "y", "a"])), JSON.stringify([0, 3, 1, 2]));
    }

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

    // ---- Dropping a row on "New Folder..." (#365) ----

    // A point on the "New Folder..." row, in the list's own coordinates,
    // where the row stands without the gap's shift of the footer.
    function newFolderPoint(list) {
        const row = findChild(list, "newFolderRow");
        verify(row !== null, "the New Folder row is there");
        const top = list.footerItem.y + row.y;
        return Qt.point(120, top + row.height / 2);
    }

    // A folder dragged onto "New Folder...": the row wears the drop
    // outline while held, and the drop asks for a new folder holding it
    // (the signal carries the dragged titles and the level the new
    // folder goes at), which stages both edits.
    function test_aFolderDroppedOnNewFolderRowAsksForAFolderHoldingIt() {
        const m = makeList();
        const outline = findChild(m.list, "newFolderDropOutline");
        verify(outline !== null);
        verify(!outline.visible);
        dragStart(m.list, "Empty");
        const p = newFolderPoint(m.list);
        mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
        tryVerify(() => outline.visible, 2000, "the outline shows while held");
        verify(m.list.dropPlan !== null && m.list.dropPlan.intoNewFolder === true, "the plan is the new folder");
        verify(!findChild(m.list, "playlistDropGhost").visible, "no ghost row, only the outline");
        drop(m.list);
        tryVerify(() => !outline.visible, 2000, "the outline goes with the drop");
        compare(m.list.folderDrops.join(), "Empty > ");
        compare(m.list.moves.length, 0, "no plain move is asked");
        tryVerify(() => m.list.treeEdits.length === 2, 2000, "both edits staged");
        compare(JSON.stringify(m.list.treeEdits.map(e => e.kind === "folder"
                    ? "folder:" + (e.parent ?? []).concat([e.name]).join("/")
                    : "move:" + e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["folder:Fresh", "move:Empty>Fresh"]));
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Fresh|Empty");
        compare(row(m.list, "Empty").depth, 1);
        verify(row(m.list, "Fresh").pendingNew);
    }

    // The new folder goes where the dragged row was: inside its parent
    // when that is a folder, at the top level when the parent is a playlist
    // holding tracks (Engine's both, which cannot hold a folder) or the
    // row was at the top level.
    function test_theNewFolderGoesWhereTheDraggedRowWas() {
        for (const [from, expected] of [["Sets/Warmup", "Sets/Warmup > Sets"],
                                         ["Crate/Inner", "Crate/Inner > "],
                                         ["Solo", "Solo > "]]) {
            const m = makeList();
            dragStart(m.list, from);
            const p = newFolderPoint(m.list);
            mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
            drop(m.list);
            compare(m.list.folderDrops.join(), expected, from);
            compare(m.list.moves.length, 0);
        }
    }

    // Escape over "New Folder..." stages nothing, and neither does a drop
    // where creating or moving is off.
    function test_escapeOrNoCreatingOverNewFolderRowStagesNothing() {
        const m = makeList();
        dragStart(m.list, "Empty");
        const p = newFolderPoint(m.list);
        mouseMove(m.list, p.x, p.y, 20, Qt.LeftButton);
        tryVerify(() => findChild(m.list, "newFolderDropOutline").visible, 2000);
        keyClick(Qt.Key_Escape);
        verify(!m.list.rowDragging);
        drop(m.list);
        compare(m.list.folderDrops.length, 0);
        compare(m.list.treeEdits.length, 0);
        compare(m.list.moves.length, 0);
        // No "New Folder..." row where creating is off: no drop on it.
        const off = makeList({canCreate: false});
        verify(!findChild(off.list, "newFolderRow").visible);
        dragStart(off.list, "Empty");
        const q = newFolderPoint(off.list);
        mouseMove(off.list, q.x, q.y, 20, Qt.LeftButton);
        verify(off.list.dropPlan === null || off.list.dropPlan.intoNewFolder !== true);
        drop(off.list);
        compare(off.list.folderDrops.length, 0);
        // Nor where the host does not move rows.
        const noMove = makeList({treeDragEnabled: false});
        dragStart(noMove.list, "Empty");
        const r = newFolderPoint(noMove.list);
        mouseMove(noMove.list, r.x, r.y, 20, Qt.LeftButton);
        verify(noMove.list.dropPlan === null);
        drop(noMove.list);
        compare(noMove.list.folderDrops.length, 0);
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
            onTreeOrderRequested: (parentTitles, order, dragged) => edits.reorderPlaylists(pioneer, engine, parentTitles,
                                                                                           order, dragged)
            onTreeMoveInOrderRequested: (titles, parentTitles, order) => edits.movePlaylistInOrder(pioneer, engine, titles,
                                                                                               parentTitles, order)
            // Wired like the page: the drop on "New Folder..." stages the
            // folder and the move into it as one ask.
            onNewFolderDropRequested: (titles, parentTitles) => edits.createFolderHolding(pioneer, engine, "Fresh",
                                                                                          parentTitles, titles)
        }
    }

    // A row moved and not saved yet is dragged again, into and out of a
    // folder that is still to be made, by the pointer like a user: every
    // move is staged, none refused, and the rows follow each one.
    function test_aMovedRowIsDraggedAgainBeforeSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        // Its rekordbox's two top-level "Playlist" would refuse the top
        // level's order below (#384): the second gets a title of its own.
        verify(stickFixture.tellRekordboxTwinsApart(stick) > 0, "the rekordbox twins get titles of their own");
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
        // Moved, and dragged again: out of the folder, before it, which is
        // the move in last and the top level's new order (#384).
        dragDrop(list, "Picked", "Crate", 0.1);
        moved(0, 4);
        compare(names(list), "All tracks|Picked|Crate");
        // And back in.
        dragDrop(list, "Picked", "Crate", 0.5);
        moved(1, 5);
        compare(names(list), "All tracks|Crate|Picked");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.kind === "order" ? "order:" + e.order.join(",")
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Crate", "Picked>Crate", "Crate/Picked>", "order:Picked,Crate", "Picked>Crate"]));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // ---- #384: a folder's playlists in the order shown, in every library ----

    // Box holds A, B and C in three orders, one per library.
    function boxStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantPlaylistsInOrder(stick, "rekordbox", ["Box/A", "Box/B", "Box/C"]));
        verify(stickFixture.plantPlaylistsInOrder(stick, "onelibrary", ["Box/C", "Box/A", "Box/B"]));
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["Box/B", "Box/C", "Box/A"]));
        return stick;
    }
    function spokenTreeEdits(edits) {
        return edits.stagedTreeEdits().map(e => e.kind === "order"
                                           ? "order " + e.parent.join("/") + ": " + e.order.join(",") + " (" + e.dragged + ")"
                                           : e.kind).join(" | ");
    }
    function boxOrderIn(stick, library) {
        return stickFixture.playlistsIn(stick, library).filter(p => p.indexOf("Box/") === 0).join(",");
    }
    function boxList(edits, pioneer, engine) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C");
        return list;
    }

    // C dragged above A by the pointer, wired like the page, and saved:
    // Box reads C, A, B in rekordbox, OneLibrary and Engine alike, and
    // Undo Last Save puts each library's own order back.
    function test_aDragWithinAFolderSavesThatOrderInEveryLibrary() {
        const stick = boxStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        compare(boxOrderIn(stick, "rekordbox"), "Box/A,Box/B,Box/C");
        compare(boxOrderIn(stick, "onelibrary"), "Box/C,Box/A,Box/B");
        compare(boxOrderIn(stick, "engine"), "Box/B,Box/C,Box/A");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxList(edits, pioneer, engine);
        dragDrop(list, "Box/C", "Box/A", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenTreeEdits(edits), "order Box: C,A,B (C)");
        tryVerify(() => names(list) === "All tracks|Box|Box/C|Box/A|Box/B", 2000, "shown in the new order");
        verify(row(list, "Box/C").pendingMove);
        saved(session);
        compare(edits.lastSavedSummary, "The playlists in \"Box\" put in the new order");
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/C,Box/A,Box/B", "the order shown in " + library);
        }
        verify(session.canUndo);
        undone(session);
        compare(boxOrderIn(stick, "rekordbox"), "Box/A,Box/B,Box/C");
        compare(boxOrderIn(stick, "onelibrary"), "Box/C,Box/A,Box/B");
        compare(boxOrderIn(stick, "engine"), "Box/B,Box/C,Box/A");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Two of one title in the order are refused when it is staged (Save
    // would leave the folder alone everywhere); a rename or delete inside
    // a folder whose order waits is refused until it is saved or undone;
    // the order is kept over a crash and staged again.
    function test_aFolderOrderIsRefusedGuardedAndKeptOverACrash() {
        const stick = boxStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(!edits.reorderPlaylists(pioneer, engine, ["Box"], ["A", "A", "B"], "A"));
        compare(edits.errorMessage, "The new order of \"Box\" was not staged: two playlists there are called \"A\", "
                + "and Seabass cannot tell them apart in every library. Rename one of them, then drag again.");
        compare(session.pendingCount, 0, "nothing staged");

        verify(edits.reorderPlaylists(pioneer, engine, ["Box"], ["B", "C", "A"], "B"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        edits.renamePlaylist(pioneer, engine, "Box/A", "Z", ["Box", "A"]);
        let said = settledEdits(edits);
        verify(said.indexOf("Save or undo the new order of \"Box\" first") > 0, said);
        verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        edits.deletePlaylist(pioneer, engine, "Box/C", ["Box", "C"]);
        said = settledEdits(edits);
        verify(said.indexOf("Save or undo the new order of \"Box\" first") > 0, said);
        compare(session.pendingCount, 1, "neither the rename nor the delete is staged");

        // Kept over a crash: staged again from the kept batch.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 1);
        compare(batch.edits[0].kind, "order-playlists");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        compare(spokenTreeEdits(edits), "order Box: B,C,A (B)");
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/B,Box/C,Box/A", "the kept order in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Box as boxStick has it, and Solo at the top level in every library.
    function boxAndSoloStick() {
        const stick = boxStick();
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantPlaylistsInOrder(stick, library, ["Solo"]), "Solo in " + library);
        }
        return stick;
    }
    function boxAndSoloList(edits, pioneer, engine) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true), node("Solo", 0, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");
        return list;
    }
    function spokenMoveAndOrder(edits) {
        return edits.stagedTreeEdits().map(e => e.kind === "order"
                                           ? "order " + e.parent.join("/") + ": " + e.order.join(",")
                                           : e.kind === "move" ? "move " + e.titles.join("/") + " > " + e.parent.join("/")
                                           : e.kind).join(" | ");
    }

    // #384 condition 1: Solo dropped by the pointer between A and B of Box,
    // wired like the page, stages the move in last and then Box's new
    // order, in that order; kept over a crash the two are staged again as
    // a pair; saved, Box reads A, Solo, B, C in rekordbox, OneLibrary and
    // Engine alike, and Solo is no longer at the top level.
    function test_aDropBetweenRowsOfAnotherFolderSavesTheMoveAndItsOrderEverywhere() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxAndSoloList(edits, pioneer, engine);
        dragDrop(list, "Solo", "Box/B", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 2, 5000);
        compare(spokenMoveAndOrder(edits), "move Solo > Box | order Box: A,Solo,B,C");
        tryVerify(() => names(list) === "All tracks|Box|Box/A|Solo|Box/B|Box/C", 2000, "shown where it lands: "
                  + names(list));

        // Kept over a crash: one drop, kept as such, staged again as a pair.
        const file = edits.leftOverEditsFile(pioneer, engine);
        list.destroy();
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(JSON.stringify(batch.edits.map(e => e.kind)), JSON.stringify(["move-playlist", "order-playlists"]));
        compare(batch.edits[1].anyway, true, "the order is kept as one drop with its move");
        compare(batch.edits[1].titles, "Solo");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([2, 2]), JSON.stringify(refusals));
        compare(spokenMoveAndOrder(edits), "move Solo > Box | order Box: A,Solo,B,C");

        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/A,Box/Solo,Box/B,Box/C", "where it was dropped in " + library);
            verify(stickFixture.playlistsIn(stick, library).indexOf("Solo") < 0, "Solo left the top level in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A drop whose order is refused takes its move back: when it is
    // staged, and when the kept pair is staged again after a crash (here
    // the kept order made to name A twice, as a stick changed meanwhile
    // could refuse it). Nothing is left staged, and each is said.
    function test_aRefusedOrderTakesItsMoveBackAtStagingAndAfterACrash() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.movePlaylistInOrder(pioneer, engine, ["Solo"], ["Box"], ["A", "Solo", "A"]), edits.errorMessage);
        const said = settledEdits(edits);
        compare(said, "The new order of \"Box\" was not staged: two playlists there are called \"A\", and Seabass "
                + "cannot tell them apart in every library. Rename one of them, then drag again. Moving \"Solo\" "
                + "into \"Box\" is not staged either, so nothing is waiting to be saved for this drop.");
        compare(session.pendingCount, 0, "the move is taken back with the order");
        compare(spokenMoveAndOrder(edits), "");

        verify(edits.movePlaylistInOrder(pioneer, engine, ["Solo"], ["Box"], ["A", "Solo", "B", "C"]),
               edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 2);
        batch.edits[1].title = ["A", "Solo", "A"].join("\u001f");
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 2]), JSON.stringify(refusals));
        verify(refusals.join(" ").indexOf("Moving \"Solo\" into \"Box\" was one drop with the new order of \"Box\", "
                                          + "so it is not kept either.") >= 0, JSON.stringify(refusals));
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        compare(again.pendingCount, 0, "neither is staged again");
        compare(spokenMoveAndOrder(edits), "");
        for (const said of refusals) {
            verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A level where one library has two playlists of one title (the
    // fixture's rekordbox, at the top level) can never take an order keyed
    // on titles: a drop there is refused when it is made, says which
    // library and title, and nothing is staged, not even the move a drop
    // from another folder comes with. Box's level has no such pair, and a
    // drop there is still staged.
    function test_anOrderALibraryCannotTellApartIsRefusedWhenDropped() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxAndSoloList(edits, pioneer, engine);
        const refusal = /^Not moved: two playlists at the top level are both called "Playlist" in rekordbox, so Seabass cannot tell them apart to write the new order\. Rename one of them in rekordbox, then drag again\./;
        const calm = said => {
            verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        };

        // Within the top level: Solo dropped above Box.
        dragDrop(list, "Solo", "Box", 0.2);
        let said = settledEdits(edits);
        verify(refusal.test(said), said);
        verify(said.endsWith("then drag again."), said);
        calm(said);
        compare(session.pendingCount, 0, "the order is not staged");
        compare(spokenMoveAndOrder(edits), "");
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");
        verify(!row(list, "Solo").pendingMove);

        // From Box to between rows of the top level: the move in last and
        // the top level's order, neither staged.
        dragDrop(list, "Box/A", "Solo", 0.2);
        said = settledEdits(edits);
        verify(refusal.test(said), said);
        verify(said.endsWith(" Moving \"A\" into the top level is not staged either, so nothing is waiting to be "
                             + "saved for this drop."), said);
        calm(said);
        compare(session.pendingCount, 0, "the move is not staged either");
        compare(spokenMoveAndOrder(edits), "");
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");

        // Box has no two of one title anywhere: its order is staged.
        dragDrop(list, "Box/C", "Box/A", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenMoveAndOrder(edits), "order Box: C,A,B");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A playlist moved into a folder that already holds one of its title
    // would make two of one name side by side, and Save refuses the whole
    // move (and the save with it). It is refused when it is dropped or
    // asked for, says where, what and in which library, and nothing is
    // staged: not the move on a folder's middle, not the move and order of
    // a drop between rows, not a move asked by name. A clash in one
    // library alone is said for that one. A move into a folder without
    // one of its title is still staged.
    function test_aMoveIntoAFolderHoldingItsTitleIsRefusedWhenDropped() {
        const stick = boxAndSoloStick();
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantPlaylistsInOrder(stick, library, ["A", "Z"]), "A and Z in " + library);
        }
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["Box/Z"]), "Box/Z in Engine alone");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true), node("Solo", 0, false, true), node("A", 0, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo|A");
        const everywhere = "Not moved: \"Box\" already holds a playlist called \"A\" in rekordbox, OneLibrary and "
                           + "Engine DJ, and two of one name side by side cannot be told apart. Rename one of them, "
                           + "then move it again.";
        const nothingStaged = (what) => {
            compare(session.pendingCount, 0, what + ": nothing is staged");
            compare(spokenMoveAndOrder(edits), "", what);
            compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo|A", what + ": the rows stay");
        };

        // On Box's middle: the move in last.
        dragDrop(list, "A", "Box", 0.5);
        compare(settledEdits(edits), everywhere);
        nothingStaged("on the folder's middle");
        // Between two rows of Box: the move in last and Box's order.
        dragDrop(list, "A", "Box/B", 0.2);
        compare(settledEdits(edits), everywhere);
        nothingStaged("between two rows");
        // Asked by name, as a kept move is staged again.
        verify(edits.movePlaylist(pioneer, engine, ["A"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), everywhere);
        nothingStaged("asked by name");
        // Box/Z is in Engine DJ alone: that is the one said.
        verify(edits.movePlaylist(pioneer, engine, ["Z"], ["Box"], ""), edits.errorMessage);
        const said = settledEdits(edits);
        compare(said, "Not moved: \"Box\" already holds a playlist called \"Z\" in Engine DJ, and two of one name "
                + "side by side cannot be told apart. Rename one of them, then move it again.");
        verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        nothingStaged("in one library");

        // Box holds no Solo: that move is staged.
        dragDrop(list, "Solo", "Box", 0.5);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenMoveAndOrder(edits), "move Solo > Box");

        // Box's A moved out first, into a new folder, by a staged move: the
        // stick still has it in Box until that is saved, so the move in is
        // refused all the same, and the sentence says to save first.
        verify(edits.createFolder(pioneer, engine, "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Box", "A"], ["Crate"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 3, 5000);
        verify(edits.movePlaylist(pioneer, engine, ["A"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "Not moved: \"Box\" still holds a playlist called \"A\" in rekordbox, OneLibrary "
                + "and Engine DJ until the waiting move of it is saved. Save that first, then move this one again.");
        compare(session.pendingCount, 3, "the move in is not staged");
        compare(spokenMoveAndOrder(edits), "move Solo > Box | folder | move Box/A > Crate");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A "/" in a title is no level (#324): folder AC holds DC and Other in
    // Engine DJ, and a playlist "AC/DC" is at the top level. DC dragged
    // within AC is told apart from the top-level one by its titles, so its
    // order is staged, not refused as two of one name, and saved.
    function test_aFolderOrderFindsTheDraggedRowByItsTitles() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC"), "two playlists spell AC/DC");
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["AC/Other"]));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const inAC = () => stickFixture.playlistsIn(stick, "engine").filter(p => p === "AC/DC" || p === "AC/Other")
                           .join(",");
        const before = inAC();
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.reorderPlaylists(pioneer, engine, ["AC"], ["Other", "DC"], "DC"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1, "staged");
        saved(session);
        compare(edits.lastSavedSummary, "The playlists in \"AC\" put in the new order");
        const after = inAC();
        verify(after !== before, before + " -> " + after);
        compare(after, "AC/DC,AC/Other,AC/DC", "Other before DC inside AC, the top-level AC/DC first as it was");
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

    // A folder dragged onto "New Folder..." (wired like the page) and
    // saved: one new folder holding the dragged one, in every library on
    // the stick (rekordbox, OneLibrary, Engine), and Undo Last Save
    // takes both back.
    function test_aFolderDroppedOnNewFolderRowSavesAsOneFolderHoldingIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Picked", 0, false, true)],
            playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Picked");
        // Drag the Box row onto "New Folder..." and let go.
        dragStart(list, "Box");
        const p = newFolderPoint(list);
        mouseMove(list, p.x, p.y, 20, Qt.LeftButton);
        tryVerify(() => list.dropPlan !== null && list.dropPlan.intoNewFolder === true, 2000, "the plan");
        drop(list);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 2, "the folder and the move into it");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Fresh", "Box>Fresh"]));
        tryVerify(() => names(list) === "All tracks|Picked|Fresh|Box", 2000, "shown as Save will leave it: "
                   + names(list));
        saved(session);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const playlists = stickFixture.playlistsIn(stick, library);
            verify(playlists.indexOf("Fresh/Box/In") >= 0, "Fresh/Box/In in " + library + ": "
                   + JSON.stringify(playlists));
            verify(playlists.indexOf("Box/In") < 0, "Box/In is gone from " + library + ": "
                   + JSON.stringify(playlists));
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") >= 0,
                   "Fresh is a top-level folder in " + library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") < 0,
                   "Box is no longer top-level in " + library);
        }
        // Undo Last Save takes both back.
        verify(session.canUndo);
        undone(session);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const playlists = stickFixture.playlistsIn(stick, library);
            verify(playlists.indexOf("Box/In") >= 0, "Box/In is back in " + library + ": " + JSON.stringify(playlists));
            verify(playlists.indexOf("Fresh/Box/In") < 0, "Fresh/Box/In is gone from " + library);
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") < 0,
                   "Fresh is gone from " + library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") >= 0, "Box is back in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A name already used at that level is refused with the same message
    // the click gives, and nothing of either edit is staged.
    function test_aTakenNameForTheDroppedFolderRefusesAndStagesNothing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Taken", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createFolderHolding(pioneer, engine, "Taken", [], ["Box"]);
        const said = settledEdits(edits);
        verify(said.indexOf("There is already a playlist \"Taken\"") === 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        compare(edits.stagedTreeEdits().length, 0);
        // The stick is as it was.
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Box/In") >= 0, library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder dropped on "New Folder..." under the dragged folder's own
    // name: the move into the new folder is refused ("cannot go inside
    // itself"), and the new folder is unstaged again, so neither edit is
    // staged and the message says why and that nothing is waiting.
    function test_aRefusedMoveUnstagesTheDroppedFolderAndSaysSo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        // The new folder takes the dragged folder's own name: the folder
        // stages (the name check skips folders), the move into it is refused.
        edits.createFolderHolding(pioneer, engine, "Box", [], ["Box"]);
        const said = settledEdits(edits);
        verify(said.indexOf("\"Box\" cannot go inside itself") === 0, said);
        verify(said.indexOf("The new folder \"Box\" is not staged either") > 0, said);
        compare(session.pendingCount, 0, "neither edit is staged");
        compare(edits.stagedTreeEdits().length, 0);
        // The stick is as it was.
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Box/In") >= 0, library);
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") >= 0, library);
        }
        compare(stickFixture.engineFolderMarks(stick).length, 0, "no marks on the stick");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // The move's own look at the stick fails (the library cannot be read
    // any more by then): the new folder staged ahead of it is unstaged
    // again, so nothing is left waiting (#365 review, SHOULD 1). The
    // stick is damaged the moment the folder stages, before the move
    // reads it, as another program could.
    function test_anUnreadableStickForTheMoveUnstagesTheDroppedFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        let damaged = false;
        const damage = () => {
            if (!damaged && session.pendingCount === 1) {
                damaged = true;
                verify(stickFixture.writeText(pioneer + "/rekordbox/export.pdb", "not a database"));
                stickFixture.forgetCatalogs(stick);
            }
        };
        session.pendingChanged.connect(damage);
        edits.createFolderHolding(pioneer, engine, "Fresh", [], ["Box"]);
        const said = settledEdits(edits);
        session.pendingChanged.disconnect(damage);
        verify(damaged, "the folder staged first");
        verify(said.indexOf("Seabass could not read the playlists of") === 0, said);
        verify(said.indexOf("The new folder \"Fresh\" is not staged either") > 0, said);
        compare(session.pendingCount, 0, "neither edit is staged");
        compare(edits.stagedTreeEdits().length, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // ---- #360: an empty Engine folder Seabass made stays a folder ----

    // A folder created and saved on a stick: on Engine the row is marked
    // in Seabass's own side store (<stick>/Seabass/engine-folders, never
    // the Engine database), so after a restart it still reads as a folder
    // (not among the playlists), takes no tracks, and the mark survives a
    // rename. When the player puts tracks into it, it is a playlist again
    // and the mark is dropped.
    function test_anEmptyFolderSeabassMadeStaysAFolderAfterARestart() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        verify(edits.createFolder(pioneer, engine, "Empty2"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        // The folders are in every library, and the marks are in the side
        // store, keyed by the playlist entity UUID (one line each).
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") >= 0, library);
        }
        const marks = stickFixture.engineFolderMarks(stick);
        compare(marks.length, 2, "one mark per folder: " + JSON.stringify(marks));
        verify(marks[0].indexOf(":") > 0, "an entity UUID, <library uuid>:<id>: " + marks[0]);
        // After a restart (a fresh read): Engine reads "Fresh" as a folder,
        // not a playlist.
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Fresh") < 0,
               "Fresh is no playlist in Engine DJ: " + JSON.stringify(stickFixture.playlistsIn(stick, "engine")));
        // No track goes into it: asked of a fresh controller, so the
        // refusal comes from the mark on the stick, not this session's
        // memory of making the folder.
        const edits2 = createTemporaryObject(realEditsComponent, testCase);
        edits2.discardLeftOverEdits(pioneer, engine);
        edits2.addToPlaylist(pioneer, engine, "Fresh", picked[0], "Picked's", -1);
        const said = settledEdits(edits2);
        verify(said.indexOf("\"Fresh\" is a folder in rekordbox, OneLibrary and Engine DJ, not a playlist, so it takes no tracks") === 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        edits2.destroy();
        wait(50);
        // A move keeps the row's id, so the mark holds: "Picked" goes
        // into the marked folder, and the folder still reads as one.
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Fresh"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Fresh/Picked") >= 0,
               "Fresh/Picked is a playlist in Engine DJ: " + JSON.stringify(enginePlaylists));
        verify(enginePlaylists.indexOf("Fresh") < 0, "Fresh is still no playlist (a folder) in Engine DJ");
        compare(stickFixture.engineFolderMarks(stick).length, 2, "the marks survived the move");
        // The player puts tracks into the other marked folder, which holds
        // no child: a playlist now. A read never writes the store, so the
        // mark is still in the file but no longer applies; the next save that
        // writes Engine playlist rows drops it (here: the move of Picked back
        // out to the top level).
        verify(stickFixture.fillEnginePlaylist(stick, "Empty2", 2) > 0);
        const afterTracks = stickFixture.playlistsIn(stick, "engine");
        verify(afterTracks.indexOf("Empty2") >= 0,
               "with tracks in it, Empty2 is a playlist in Engine: " + JSON.stringify(afterTracks));
        compare(stickFixture.engineFolderMarks(stick).length, 2, "the read path does not write the store");
        verify(edits.movePlaylist(pioneer, engine, ["Fresh", "Picked"], [], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const enginePlaylists2 = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists2.indexOf("Picked") >= 0 && enginePlaylists2.indexOf("Fresh/Picked") < 0,
               "Picked is back at the top level: " + JSON.stringify(enginePlaylists2));
        verify(enginePlaylists2.indexOf("Fresh") < 0, "Fresh is still a folder in Engine DJ");
        compare(stickFixture.engineFolderMarks(stick).length, 1,
                "the save dropped the mark of the row that gained tracks; the folder's own stays");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder saved on a stick, then Undo Last Save: the mark is taken
    // back with the row -- the side store file the save created is removed
    // -- and the playlist made next, which takes the freed id over, is a
    // playlist, not a folder.
    function test_undoLastSaveTakesTheMarksFileBackAndAReusedIdIsAPlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(stickFixture.engineFolderMarks(stick).length, 1, "the save wrote one mark");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Fresh") < 0,
               "Fresh is no playlist in Engine DJ (a folder through its mark)");
        // Undo Last Save takes the folder and its mark back.
        verify(session.canUndo);
        undone(session);
        compare(stickFixture.engineFolderMarks(stick).length, 0,
                "Undo Last Save removed the marks file the save created");
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Fresh") < 0, "Fresh is gone from " + library);
        }
        // The next playlist made takes the freed id over: a playlist, not a
        // folder, and no mark appears for it.
        verify(edits.createPlaylist(pioneer, engine, "Reused"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(stickFixture.engineFolderMarks(stick).length, 0, "no mark for the reused id");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Reused") >= 0,
               "the reused id is a playlist in Engine DJ: " + JSON.stringify(stickFixture.playlistsIn(stick, "engine")));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A move the session's stage() refuses -- the stick locked by another
    // Seabass here -- is said: what happened, why, and what next, and
    // nothing is staged. (Before, the callback returned without a word.)
    function test_aMoveTheSessionRefusesAtStagingSaysSoAndStagesNothing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const libraryId = EditSessionRegistry.libraryIdForPath(pioneer);
        verify(libraryId.length > 0, "the stick has a library id");
        const session = EditSessionRegistry.sessionFor(libraryId);
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        // Another Seabass takes the library's lock: the session's stage()
        // refuses the move when its lookup lands.
        controllerFixture.holdLibraryAsAnotherInstance(libraryId);
        edits.movePlaylist(pioneer, engine, ["Box", "In"], [], "");
        const said = settledEdits(edits);
        verify(said.indexOf("was not staged") >= 0, said);
        verify(said.indexOf("locked") >= 0, said);
        verify(said.indexOf("Nothing is waiting to be saved") >= 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        compare(edits.stagedTreeEdits().length, 0);
        controllerFixture.releaseOtherInstanceHold();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A move asked while a save writes is refused at once, with what
    // happened, why, and what next -- not only the save's own sentence.
    function test_aMoveAskedWhileASaveWritesIsRefusedAndSaysSo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Pre"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(session.pendingCount, 1, "the folder is staged");
        // The save starts (writing is set at once), then the move is asked.
        session.save();
        tryCompare(session, "writing", true, 5000);
        edits.movePlaylist(pioneer, engine, ["Box", "In"], [], "");
        const said = edits.errorMessage;
        verify(said.indexOf("was not staged") >= 0, said);
        verify(said.indexOf("saving") >= 0, said);
        verify(said.indexOf("Nothing is waiting to be saved") >= 0, said);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0, "only the save's folder went");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    Component {
        id: twinScanComponent
        ScanController {}
    }

    // "DC" in the folder "AC" beside a top-level "AC/DC": the sidebar has a
    // row for each, by a name of its own, with its own tracks and count
    // (#324). The other playlists keep their path.
    function test_twoPlaylistsOfOnePathAreTwoRows() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const scan = createTemporaryObject(twinScanComponent, testCase);
        scan.scan("engine", stick + "/Engine Library");
        tryCompare(scan, "busy", false, 60000);
        compare(scan.errorMessage, "");
        const rows = scan.playlistTreeRows.filter(r => r.path.indexOf("AC") === 0);
        const said = rows.map(r => [r.path, r.name, r.depth, r.folder, r.parent].join("|")).sort();
        compare(said.join("\n"), ["AC/DC (DC in AC)|DC|1|false|AC", "AC/DC (top level)|AC/DC|0|false|",
                                  "AC|AC|0|true|"].sort().join("\n"));
        const inside = "AC/DC (DC in AC)";
        const top = "AC/DC (top level)";
        compare(scan.playlistTrackCounts[inside], 2);
        compare(scan.playlistTrackCounts[top], 1);
        compare(scan.playlistNames.filter(n => n === inside || n === top).length, 2);
        compare(scan.playlistOwnName(inside), "DC");
        compare(scan.playlistOwnName(top), "AC/DC");
        compare(scan.playlistSummary(inside).count, 2);
        scan.filterByPlaylist(top);
        compare(scan.tracks.trackCount(), 1, "the top-level one's own track");
        scan.filterByPlaylist(inside);
        compare(scan.tracks.trackCount(), 2, "the two of the one in the folder");
        compare(scan.folderTracks([inside, top]).map(t => t.folderPlaylist).join(" "), "DC DC AC/DC");
        // The folder renamed: what it holds goes along, its twin stays.
        scan.setPlaylistAliases({"AC": "Volt"});
        compare(scan.playlistNames.filter(n => n === "Volt/DC" || n === top).length, 2, scan.playlistNames.join(" "));
        compare(scan.playlistTrackCounts["Volt/DC"], 2);
        compare(scan.playlistOwnName("Volt/DC"), "DC");
        compare(scan.playlistOwnName(top), "AC/DC");
    }

    // By the names the sidebar has for them: either of the two can be
    // renamed, which is the way out, and any other edit says so and stages
    // nothing. The rename is of that row alone, also when it is kept over a
    // crash (#324).
    // A rename of one of two playlists of one path, kept over a crash, and
    // the other one gone from the stick meanwhile: Browse lists the one left
    // by its path alone, and the rename is of that row.
    function test_aKeptRenameAfterTheOtherOfItsPathIsGone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = () => {
            scan.scan("engine", engine);
            tryCompare(scan, "busy", false, 60000);
        };
        const shown = () => scan.playlistNames.filter(n => n.indexOf("AC/DC") === 0 || n === "Volt" || n === "Ampere").sort().join("|");
        const top = "AC/DC (top level)";
        read();
        const file = scan.folderTracks(["AC/DC (DC in AC)"])[0].filePath;
        edits.renamePlaylist(pioneer, engine, top, "Volt", ["AC/DC"]);
        tryCompare(edits, "busy", false, 60000);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.deleteEnginePlaylistByTitles(stick, ["AC", "DC"]), "the other one is gone");

        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        read();
        compare(shown(), "AC/DC", "the one left goes by its path");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({"AC/DC": "Volt"}));
        verify(edits.isRenameStaged("AC/DC"), "the rename is of the row on screen");
        scan.setPlaylistAliases(edits.pendingRenames);
        compare(shown(), "Volt");
        // Renamed again, and given a track: both reach it at Save.
        edits.renamePlaylist(pioneer, engine, "Volt", "Ampere", ["Volt"]);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({"AC/DC": "Ampere"}));
        edits.addToPlaylist(pioneer, engine, "Ampere", file, "T", -1, "", ["Ampere"]);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 2);
        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        scan.setPlaylistAliases({});
        read();
        compare(shown(), "Ampere");
        compare(scan.playlistTrackCounts["Ampere"], 2);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A "/" typed in a playlist's name is part of its one title (#324): made
    // new, renamed before Save and after, kept over a restart, and written
    // as one top-level playlist in every library, never as a folder.
    function test_aTypedNameWithASlashIsOneTitle() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = (format) => {
            scan.scan(format, format === "engine" ? engine : pioneer);
            tryCompare(scan, "busy", false, 60000);
        };
        const settled = (what) => {
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "", what);
        };
        read("engine");
        const file = scan.tracks.trackAt(0).filePath;

        verify(!edits.createPlaylist(pioneer, engine, "AC;DC"), "Engine parts titles with a ;");
        compare(edits.errorMessage, "A playlist name cannot hold \";\": Engine DJ uses that character to tell a name from its folder. " +
                "Choose another name.");
        for (const name of ["AC/DC", "AC;DC"]) {
            verify(!edits.createFolder(pioneer, engine, name, []), "no folder " + name);
            compare(edits.errorMessage, "A folder name cannot hold \"/\" or \";\": Seabass finds it by its path, where " +
                    "\"/\" parts the names, and Engine DJ uses \";\" for that. Choose another name.");
        }

        edits.createPlaylist(pioneer, engine, "Draft/One");
        settled("created");
        edits.addToPlaylist(pioneer, engine, "Draft/One", file, "T");
        settled("a track added to it");
        // The fixture's libraries spell the file differently: asked, and yes.
        edits.addAnyway("Draft/One", file);
        settled("added where it has a row");
        edits.renamePlaylist(pioneer, engine, "Draft/One", "AC/DC");
        settled("renamed before it is made");
        edits.renamePlaylist(pioneer, engine, "Playlist 001", "Back/In Black", ["Playlist 001"]);
        settled("one of the stick's renamed");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["AC/DC"]));
        compare(session.pendingCount, 3);

        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        settled("kept over a restart");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["AC/DC"]));
        compare(session.pendingCount, 3);

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            read(format);
            for (const name of ["AC/DC", "Back/In Black"]) {
                const rows = scan.playlistTreeRows.filter(r => r.path === name);
                compare(JSON.stringify(rows.map(r => [r.name, r.depth, r.folder])), JSON.stringify([[name, 0, false]]),
                        format);
            }
            compare(scan.playlistTreeRows.filter(r => ["AC", "Back", "Draft"].indexOf(r.name) >= 0).length, 0,
                    format + ": no folder made of it");
            verify(scan.playlistNames.indexOf("Playlist 001") < 0, format);
        }
        compare(scan.playlistTrackCounts["AC/DC"], 1);

        // Taken now, whichever way it is asked for.
        edits.createPlaylist(pioneer, engine, "AC/DC");
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("There is already a playlist or folder that reads \"AC/DC\"") === 0, edits.errorMessage);
        edits.renamePlaylist(pioneer, engine, "Back/In Black", "AC/DC", ["Back/In Black"]);
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("There is already a playlist or folder that reads \"AC/DC\"") === 0, edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // "A/B" the playlist, and B moved into the folder A, read the same, and
    // no library may hold both: refused in either order, when staged (#324).
    function test_aMoveAndANewNameThatReadTheSameAreRefusedInBothOrders() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            for (const folder of ["A", "Box"]) {
                verify(stickFixture.plantFolder(stick, folder, library), folder + " planted in " + library);
            }
        }
        for (const name of ["B", "C"]) {
            compare(stickFixture.plantPlaylist(stick, name, all, 1).length, 1);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "A/Keep", all, 1, ["A", "Keep"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const stage = (call) => {
            call();
            tryCompare(edits, "busy", false, 60000);
            return edits.errorMessage;
        };
        const create = name => () => edits.createPlaylist(pioneer, engine, name);
        const rename = name => () => edits.renamePlaylist(pioneer, engine, "C", name, ["C"]);
        const move = (name, into) => () => edits.movePlaylist(pioneer, engine, [name], [into], "");
        const pairs = [
            {what: "new, B", name: create("A/B"), tree: move("B", "A")},
            {what: "renamed, B", name: rename("A/B"), tree: move("B", "A")},
            {what: "new, a folder's own", name: create("A/Box/In"), tree: move("Box", "A")},
            {what: "renamed, a folder's own", name: rename("A/Box/In"), tree: move("Box", "A")},
            {what: "new, a new folder", name: create("A/Fresh"),
             tree: () => edits.createFolder(pioneer, engine, "Fresh", ["A"])},
            {what: "new, a new folder holding", name: create("Fresh/B"), staged: 1,
             tree: () => edits.createFolderHolding(pioneer, engine, "Fresh", [], ["B"])}];
        const wrong = [];
        for (const pair of pairs) {
            for (const nameFirst of [true, false]) {
                const first = nameFirst ? pair.name : pair.tree;
                const second = nameFirst ? pair.tree : pair.name;
                compare(stage(first), "", pair.what);
                const waiting = session.pendingCount;
                verify(waiting > 0, pair.what);
                const said = stage(second);
                if (said.length === 0 || session.pendingCount !== waiting) {
                    wrong.push(pair.what + (nameFirst ? ", name first" : ", tree first") + ": \"" + said + "\"");
                }
                edits.discardLeftOverEdits(pioneer, engine);
                session.discard();
                tryCompare(session, "pendingCount", 0);
            }
        }
        compare(wrong.join("; "), "");
        // Others are not in the way.
        compare(stage(create("A/Other")), "");
        compare(stage(move("B", "A")), "");
        compare(session.pendingCount, 2);
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A new playlist staged where it was missing, in no library yet, is
    // renamed as any new one: to a name with a "/", and saved (#324).
    function test_aPlaylistMadeWhereMissingTakesANameWithASlash() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createPlaylistWhereMissing(pioneer, engine, "Own Recordings");
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        edits.renamePlaylist(pioneer, engine, "Own Recordings", "Live/2026");
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["Live/2026"]));
        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.lastSummary.error || "", "");
        compare(session.pendingCount, 0);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Live/2026") >= 0, library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Live") < 0, library + ": no folder of it");
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    function test_oneOfTwoPlaylistsOfOnePathIsRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = () => {
            scan.scan("engine", engine);
            tryCompare(scan, "busy", false, 60000);
        };
        const inside = "AC/DC (DC in AC)";
        const top = "AC/DC (top level)";
        read();
        const file = scan.folderTracks([top])[0].filePath;
        const refused = call => {
            call();
            tryCompare(edits, "busy", false, 60000);
            verify(edits.errorMessage.indexOf("More than one playlist is called \"AC/DC\" (in Engine DJ)") === 0,
                   edits.errorMessage);
            compare(session.pendingCount, 0);
        };
        refused(() => edits.addToPlaylist(pioneer, engine, inside, file, "T", -1, "", ["AC", "DC"]));
        refused(() => edits.removeFromPlaylist(pioneer, engine, top, file, "T", ["AC/DC"]));
        refused(() => edits.moveInPlaylist(pioneer, engine, inside, file, "T", 0, ["AC", "DC"]));
        refused(() => edits.deletePlaylist(pioneer, engine, top, ["AC/DC"]));
        refused(() => edits.deletePlaylistWithTracks(pioneer, engine, top, -1, ["AC/DC"]));
        refused(() => edits.planDeleteWithTracks(pioneer, engine, inside, ["AC", "DC"]));

        const renamed = (name, to, titles) => {
            edits.renamePlaylist(pioneer, engine, name, to, titles);
            tryCompare(edits, "busy", false, 60000);
        };
        renamed(top, "Volt", ["AC/DC"]);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 1);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        verify(edits.isRenameStaged(top) && !edits.isRenameStaged(inside), "the rename is of one row");
        scan.setPlaylistAliases(edits.pendingRenames);
        compare(scan.playlistNames.filter(n => n === "Volt" || n === inside || n === top).sort().join("|"),
                [inside, "Volt"].sort().join("|"));
        // The other one would take its place in the list of edits.
        renamed(inside, "Ohm", ["AC", "DC"]);
        verify(edits.errorMessage.indexOf("Save that first") > 0, edits.errorMessage);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        // Named again, and back.
        renamed("Volt", "Ampere", ["Volt"]);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Ampere"}));

        // Kept over a crash: the same one.
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(session.pendingCount, 0);
        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Ampere"}));

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        read();
        compare(scan.playlistNames.filter(n => n.indexOf("AC/DC") === 0 || n === "Ampere").sort().join("|"), "AC/DC|Ampere",
                "one playlist is left of that path, and goes by it");
        compare(scan.playlistTrackCounts["AC/DC"], 2, "the one in the folder, with its tracks");
        compare(scan.playlistTrackCounts["Ampere"], 1);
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
            verify(edits.errorMessage.indexOf("More than one playlist is called \"AC/DC\" (in Engine DJ)") === 0,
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

    // The line after a save is a sentence about what was done, not
    // "<path> saved: <action>": a folder deleted from the folder it was in
    // reads Folder "Sub" deleted from "Track IDs". And the delete does what
    // it says: the folder is gone from the library, its parent stays.
    function test_aSaveIsSaidAsASentenceAboutTheFolderOrPlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        compare(stickFixture.plantPlaylist(stick, "Picked", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const staged = ok => {
            verify(ok, edits.errorMessage);
            compare(settledEdits(edits), "");
        };
        staged(edits.createFolder(pioneer, engine, "Track IDs"));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Track IDs\" created");
        staged(edits.createFolder(pioneer, engine, "Sub", ["Track IDs"]));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Sub\" created in \"Track IDs\"");
        staged(edits.movePlaylist(pioneer, engine, ["Picked"], ["Track IDs"], ""));
        saved(session);
        compare(edits.lastSavedSummary, "\"Picked\" moved to \"Track IDs\"");
        staged(edits.renamePlaylist(pioneer, engine, "Track IDs/Picked", "Chosen", ["Track IDs", "Picked"]));
        saved(session);
        compare(edits.lastSavedSummary, "\"Track IDs/Picked\" renamed to \"Track IDs/Chosen\"");
        staged(edits.deletePlaylist(pioneer, engine, "Track IDs/Chosen"));
        saved(session);
        compare(edits.lastSavedSummary, "Playlist \"Track IDs/Chosen\" deleted");

        const plan = plannedDelete(edits, pioneer, engine, ["Track IDs", "Sub"]);
        verify(plan !== null, edits.errorMessage);
        staged(edits.deleteFolder(pioneer, engine, ["Track IDs", "Sub"], plan.contents));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Sub\" deleted from \"Track IDs\"");
        compare(plannedDelete(edits, pioneer, engine, ["Track IDs", "Sub"]), null, "the folder is gone");
        verify(plannedDelete(edits, pioneer, engine, ["Track IDs"]) !== null, "its parent stays");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A playlist is said by its whole name (a "/" in a name cannot be told
    // from a folder level in the joined path, and a split would name a
    // folder that is not there): "House/Picked" is neither "Picked" in
    // "House" nor an invented parent.
    function test_aPlaylistIsSaidWholeNotAsOneInAnInventedFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const other = stickFixture.plantPlaylist(stick, "Other", all, 1);
        compare(other.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "House"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["House"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(edits.deletePlaylist(pioneer, engine, "House/Picked"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(edits.lastSavedSummary, "Playlist \"House/Picked\" deleted");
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
    // the playlist wait, Keep takes both back, as Keep on its playlist
    // does; a delete agreed for what it held before is refused when it
    // holds as many playlists, but others; kept over a crash, and refused
    // when the record says it held something else; saved, the folder is
    // gone, and Undo Last Save brings it back with its playlist.
    function test_aFolderWithAPlaylistIsDeletedKeptAndUndone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const other = stickFixture.plantPlaylist(stick, "Other", all, 1);
        compare(other.length, 1);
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
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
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
        // Nor does a track go into its playlist, out of it, or move in it.
        const going = "the folder \"Box\" waits to be deleted";
        verify(!edits.addToPlaylist(pioneer, engine, "Box/Picked", other[0], "Other's", -1));
        verify(edits.errorMessage.indexOf("Adding a track to \"Box/Picked\"") === 0, edits.errorMessage);
        verify(edits.errorMessage.indexOf(going) > 0, edits.errorMessage);
        verify(!edits.addToPlaylist(pioneer, engine, "Other", picked[0], "Picked's", -1, "Box/Picked"));
        verify(edits.errorMessage.indexOf(going) > 0, "nor is one moved out of it: " + edits.errorMessage);
        verify(!edits.moveInPlaylist(pioneer, engine, "Box/Picked", picked[0], "Picked's", 0));
        verify(edits.errorMessage.indexOf("Moving a track in \"Box/Picked\"") === 0, edits.errorMessage);
        verify(!edits.removeFromPlaylist(pioneer, engine, "Box/Picked", picked[0], "Picked's"));
        verify(edits.errorMessage.indexOf("Removing a track from \"Box/Picked\"") === 0, edits.errorMessage);
        compare(session.pendingCount, 2);

        // Keep takes all of it back, and so does Keep on its playlist.
        edits.keepFolder("Box");
        compare(session.pendingCount, 0);
        verify(!edits.isFolderDeleteStaged("Box"));
        verify(!edits.isPlaylistStaged("Box/Picked"));
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        edits.keepPlaylist("Box/Picked");
        compare(session.pendingCount, 0, "the playlist is kept with its folder");
        verify(!edits.isFolderDeleteStaged("Box"));
        verify(!edits.isPlaylistStaged("Box/Picked"));

        // The same for a playlist deleted on its own: Save would make the
        // edit after the delete, find no playlist and stop whole.
        verify(edits.deletePlaylist(pioneer, engine, "Other"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        const gone = " cannot be staged now: the playlist \"Other\" is to be deleted when you Save. Keep the playlist "
                   + "first (its menu, Keep this playlist), then try again.";
        verify(!edits.addToPlaylist(pioneer, engine, "Other", picked[0], "Picked's", -1));
        compare(edits.errorMessage, "Adding a track to \"Other\"" + gone);
        verify(!edits.addToPlaylist(pioneer, engine, "Box/Picked", other[0], "Other's", -1, "Other"));
        compare(edits.errorMessage, "Adding a track to \"Box/Picked\"" + gone);
        verify(!edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0));
        compare(edits.errorMessage, "Moving a track in \"Other\"" + gone);
        verify(!edits.removeFromPlaylist(pioneer, engine, "Other", other[0], "Other's"));
        compare(edits.errorMessage, "Removing a track from \"Other\"" + gone);
        compare(session.pendingCount, 1);
        edits.keepPlaylist("Other");
        compare(session.pendingCount, 0);
        // Asked for while the delete is still being looked up: refused in
        // its turn. Kept, it is taken.
        verify(edits.deletePlaylist(pioneer, engine, "Other"), edits.errorMessage);
        verify(edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0), edits.errorMessage);
        compare(settledEdits(edits), "Moving a track in \"Other\"" + gone);
        compare(session.pendingCount, 1);
        edits.keepPlaylist("Other");
        verify(edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        session.discard();
        compare(session.pendingCount, 0);

        // Agreed for what it held: one playlist in, the other out, it holds
        // as many as before, and the delete is refused.
        verify(edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(edits.movePlaylist(pioneer, engine, ["Box", "Picked"], [], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        edits.deleteFolder(pioneer, engine, ["Box"], plan.contents);
        const drifted = settledEdits(edits);
        verify(drifted.indexOf("The folder \"Box\" is not as it was when you chose to delete it") === 0, drifted);
        verify(drifted.indexOf("\"Box/Other\" is new in it") >= 0, drifted);
        verify(drifted.indexOf("\"Box/Picked\" is gone from it") >= 0, drifted);
        compare(session.pendingCount, 0);
        const now = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(now !== null, edits.errorMessage);
        compare(now.playlists, 1);

        // Kept over a crash; a record that says it held something else is
        // refused, as written it is kept.
        verify(edits.deleteFolder(pioneer, engine, ["Box"], now.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const written = stickFixture.readText(file);
        const record = JSON.parse(written);
        compare(record.edits.length, 1, "one call staged it all");
        verify(record.edits[0].title.indexOf("Box/Other") >= 0, JSON.stringify(record.edits[0]));
        record.edits[0].title = record.edits[0].title.split("Box/Other").join("Box/Elsewhere");
        verify(stickFixture.writeText(file, JSON.stringify(record)));
        const keptOnce = (expectKept) => {
            const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
            verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
            tryCompare(kept, "count", 1, 60000);
            const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
            kept.destroy();
            compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([expectKept, 1]), JSON.stringify(refusals));
            return refusals.join(" ");
        };
        edits = createTemporaryObject(realEditsComponent, testCase);
        const refused = keptOnce(0);
        verify(refused.indexOf("not as it was when you chose to delete it") >= 0, refused);
        verify(refused.indexOf("\"Box/Other\" is new in it") >= 0, refused);
        verify(refused.indexOf("\"Box/Elsewhere\" is gone from it") >= 0, refused);
        compare(session.pendingCount, 0);
        verify(stickFixture.writeText(file, written));
        keptOnce(1);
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
        verify(edits.deleteFolder(pioneer, engine, ["Empty"], plan.contents), edits.errorMessage);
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
        verify(stickFixture.fillEnginePlaylist(stick, "Grown", 2) > 0, "Engine DJ's Grown lists tracks");
        verify(stickFixture.plantFolder(stick, "Both Ways", "engine"));
        verify(stickFixture.fillEnginePlaylist(stick, "Both Ways", 2) > 0, "Engine DJ's Both Ways lists tracks");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);

        compare(plannedDelete(edits, pioneer, engine, ["Grown"]), null);
        verify(edits.errorMessage.indexOf("\"Grown\" is a folder in rekordbox but a playlist with tracks in Engine")
               === 0, edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Grown"], []);
        verify(settledEdits(edits).indexOf("a playlist with tracks in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);

        compare(plannedDelete(edits, pioneer, engine, ["Both Ways"]), null);
        verify(edits.errorMessage.indexOf("\"Both Ways\" holds tracks as well as playlists in Engine") === 0,
               edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Both Ways"], []);
        verify(settledEdits(edits).indexOf("holds tracks as well as playlists in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A name that is a folder in rekordbox and a playlist in OneLibrary
    // is refused when its delete is asked: Seabass cannot tell what it
    // would take.
    function test_aFolderThatIsAPlaylistElsewhereIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Mix", "rekordbox"));
        compare(stickFixture.plantPlaylist(stick, "Mix", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        compare(plannedDelete(edits, pioneer, engine, ["Mix"]), null);
        verify(edits.errorMessage.indexOf("\"Mix\" is a folder in one library and a playlist in another") === 0,
               edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A rename kept by a build from before #324 has no titles: replayed,
    // one whose name holds a "/" is refused, saying how to go on, never
    // guessed into a folder; one without a "/" is renamed as before.
    function test_aRenameKeptWithoutTitlesIsNotGuessed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Top/Inner", ["onelibrary"], 0, ["Top/Inner"]).length, 0);
        compare(stickFixture.plantPlaylist(stick, "Solo", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.renamePlaylist(pioneer, engine, "Top/Inner", "Outer", ["Top/Inner"]), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.renamePlaylist(pioneer, engine, "Solo", "Duo", ["Solo"]), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);

        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const record = JSON.parse(stickFixture.readText(file));
        compare(record.edits.length, 2, JSON.stringify(record));
        for (const e of record.edits) {
            compare(e.kind, "rename", JSON.stringify(e));
            e.title = "";
        }
        verify(stickFixture.writeText(file, JSON.stringify(record)));

        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 2]), JSON.stringify(refusals));
        const replayed = refusals.join(" ");
        verify(replayed.indexOf("\"Top/Inner\" is not renamed: without its titles") >= 0, replayed);
        verify(replayed.indexOf("Scan the stick again and rename it once more.") > 0, replayed);
        compare(session.pendingCount, 1);
        edits.discardLeftOverEdits(pioneer, engine);
        EditSessionRegistry.discardAll();
    }

    // A folder's playlist deleted by the first half of a Save, the folder
    // refused by the second (export.pdb's new copy has a folder in its
    // way; the playlist is OneLibrary's alone, so the first half never
    // writes export.pdb): the summary says the playlists are gone, the
    // folder is not, and that Undo Last Save brings them back; kept over a
    // restart, it says that save deleted them.
    function test_aFolderRefusedAfterItsPlaylistsWentSaysHowToUndo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Box", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Box", "onelibrary"));
        compare(stickFixture.plantPlaylist(stick, "In", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.movePlaylist(pioneer, engine, ["In"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") >= 0,
               JSON.stringify(stickFixture.playlistsIn(stick, "onelibrary")));

        const plan = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(plan !== null, edits.errorMessage);
        compare(plan.playlists, 1);
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);

        const obstacle = pioneer + "/rekordbox/export.pdb.tmp-seabass-write";
        verify(stickFixture.makeDirectory(obstacle + "/in the way"));
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        verify(stickFixture.removePath(obstacle + "/in the way") && stickFixture.removePath(obstacle));
        const said = summary.error ?? "";
        verify(said.indexOf("Your other edits are saved") === 0, JSON.stringify(summary));
        verify(said.indexOf("The playlists inside \"Box\" are deleted already and the folder is not") > 0, said);
        verify(said.indexOf("Undo Last Save") > 0, said);
        verify(said.indexOf("nothing of it was changed") < 0, said);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") < 0, "the first half deleted it");
        verify(edits.isFolderDeleteStaged("Box"));

        // Kept over a restart: its own playlists are gone, and it says the
        // save that did not finish deleted them, and how to get them back.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(session.pendingCount, 0);
        const record = JSON.parse(stickFixture.readText(file));
        compare(record.edits.length, 1, JSON.stringify(record));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        const replayed = refusals.join(" ");
        verify(replayed.indexOf("The playlists inside \"Box\" were deleted by a save that did not finish") >= 0,
               replayed);
        verify(replayed.indexOf("Undo Last Save") > 0, replayed);
        verify(replayed.indexOf("is gone from it") < 0, replayed);
        compare(session.pendingCount, 0);

        // As it says: Undo Last Save.
        compare(session.pendingCount, 0);
        verify(session.canUndo);
        undone(session);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") >= 0, "Undo brought it back");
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
                            + "Engine DJ") === 0, said);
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

    // #405: a folder renamed from Browse is renamed in every library,
    // rekordbox's and OneLibrary's folder as much as Engine's playlist
    // that holds the others, and what it holds goes along. Staged, it
    // shows under the new name and Keep takes it back; nothing is written
    // before Save.
    function test_aFolderIsRenamedInEveryLibrary() {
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
        const under = (library, folder) => stickFixture.playlistsIn(stick, library)
            .filter(p => p === folder || p.indexOf(folder + "/") === 0).join(",");
        for (const library of all) {
            compare(under(library, "Box"), "Box/Picked",
                    "set up in " + library);
        }
        const count = (library, path) => library === "engine" ? stickFixture.enginePlaylistTrackIds(stick, path).length
            : stickFixture.playlistTrackCountIn(stick, library, path);
        const tracksBefore = all.map(library => count(library, "Box/Picked"));

        // A name another node has: refused, nothing staged.
        edits.renameFolder(pioneer, engine, ["Box"], "Other");
        compare(settledEdits(edits), "There is already a playlist or folder that reads \"Other\" (in rekordbox, " +
                "OneLibrary, Engine DJ). Choose another name.", "a taken name is refused, saying why");
        compare(session.pendingCount, 0);
        // A name no playlist may have.
        verify(!edits.renameFolder(pioneer, engine, ["Box"], "A;B"));
        verify(edits.errorMessage.length > 0);
        compare(session.pendingCount, 0);

        // Staged: shown under the new name, Keep takes it back.
        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        verify(edits.isRenameStaged("Crate"), "staged under the new name");
        edits.keepPlaylistName("Crate");
        compare(session.pendingCount, 0, "Keep takes the folder's rename back");

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        for (const library of all) {
            compare(under(library, "Box"), "Box/Picked", "nothing written before Save in " + library);
        }

        // Kept over a crash: staged again from the kept batch.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 1);
        compare(batch.edits[0].kind, "rename-folder");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        verify(edits.isRenameStaged("Crate"));
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        compare(edits.lastSavedSummary.indexOf("Folder \"Box\" renamed to \"Crate\"") >= 0, true,
                edits.lastSavedSummary);
        for (const library of all) {
            compare(under(library, "Crate"), "Crate/Picked", "renamed in " + library);
            compare(under(library, "Box"), "", "the old name is gone in " + library);
            compare(count(library, "Crate/Picked"), tracksBefore[all.indexOf(library)],
                    "the playlist inside keeps its track in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405c review: a new top-level playlist titled with a "/" (#324) that
    // reads like a path under the folder waiting to be renamed, by its old
    // name or its new one, is a title: an add where missing stages, and at
    // Save it is top-level in every library, with no "Box" folder made.
    function test_aSlashTitleIsNotARenamedFoldersPath() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Box/Picked", all, 2, ["Box", "Picked"]);
        compare(picked.length, 2);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        // Picked's track, which the fixture's Engine has no row for.
        const file = picked[1];

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        const titles = ["Box/New Here", "Crate/Also New"];
        for (const name of titles) {
            edits.createPlaylist(pioneer, engine, name);
            compare(settledEdits(edits), "", "made " + name);
            edits.addToPlaylistMakingItWhereMissing(pioneer, engine, name, file, "T", -1);
            compare(settledEdits(edits), "", "an add where missing to " + name);
            // The fixture's libraries spell the file differently: asked, and yes.
            edits.addAnyway(name, file);
            compare(settledEdits(edits), "", "added where it has a row in " + name);
        }
        compare(session.pendingCount, 5, "the rename, both made and both adds");

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        for (const format of all) {
            scan.scan(format, format === "engine" ? engine : pioneer);
            tryCompare(scan, "busy", false, 60000);
            for (const name of titles) {
                const rows = scan.playlistTreeRows.filter(r => r.path === name);
                compare(JSON.stringify(rows.map(r => [r.name, r.depth, r.folder])),
                        JSON.stringify([[name, 0, false]]), format + ": " + name + " top-level");
                compare(scan.playlistTrackCounts[name], format === "engine" ? 0 : 1, format + ": the track in " + name);
            }
            compare(scan.playlistTreeRows.filter(r => r.name === "Box").length, 0, format + ": no Box made");
            compare(scan.playlistTreeRows.filter(r => r.name === "Crate" && r.folder).length, 1, format + ": Crate");
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: after a folder rename is staged, the playlists inside it
    // are edited by their new path; one staged by the old path is refused,
    // saying where it is now. Playlists only rekordbox and OneLibrary have
    // go along like the others, and edits to them land at Save.
    function test_editsInsideARenamedFolderUseTheNewPath() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const pioneerOnly = ["rekordbox", "onelibrary"];
        // Every planted playlist starts with the fixture's first track:
        // the add takes Picked's second, which "Only" lacks.
        const picked = stickFixture.plantPlaylist(stick, "Box/Picked", all, 2, ["Box", "Picked"]);
        compare(picked.length, 2);
        compare(stickFixture.plantPlaylist(stick, "Box/Only", pioneerOnly, 1, ["Box", "Only"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Box/Zed", pioneerOnly, 1, ["Box", "Zed"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Loose", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const under = (library, folder) => stickFixture.playlistsIn(stick, library)
            .filter(p => p.indexOf(folder + "/") === 0).sort().join(",");
        compare(under("rekordbox", "Box"), "Box/Only,Box/Picked,Box/Zed");
        compare(under("engine", "Box"), "Box/Picked");

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);

        // By the old path: refused, nothing staged.
        edits.renamePlaylist(pioneer, engine, "Box/Only", "Solo", ["Box", "Only"]);
        compare(settledEdits(edits), "\"Box/Only\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Only\". Edit it there, or Save first.", "a rename by the old path");
        edits.deletePlaylist(pioneer, engine, "Box/Zed", ["Box", "Zed"]);
        compare(settledEdits(edits), "\"Box/Zed\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Zed\". Edit it there, or Save first.", "a delete by the old path");
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Box/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Box/Only\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Only\". Edit it there, or Save first.", "an add where missing by the old path");
        // One not on the stick yet, by the old path: said where it would be.
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Box/New Here", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Box/New Here\" is in \"Box\", which waits to be renamed \"Crate\". Save " +
                "first, then add to \"Crate/New Here\".", "a new one where missing by the old path");
        compare(session.pendingCount, 1, "nothing staged by the old path");

        // Made where missing, moved into or given a new folder by the new
        // name: the stick has no "Crate" until Save.
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Crate/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Crate/Only\" is in \"Crate\", which is \"Box\" until you Save. Save " +
                "first, then add to it.", "an add where missing by the new path");
        edits.movePlaylist(pioneer, engine, ["Loose"], ["Crate"], "");
        compare(settledEdits(edits), "\"Crate\" is the new name of \"Box\", given when you Save. Save first, then " +
                "try again.", "a move into the renamed folder");
        edits.createFolder(pioneer, engine, "Inner", ["Crate"]);
        compare(settledEdits(edits), "\"Crate\" is the new name of \"Box\", given when you Save. Save first, then " +
                "try again.", "a new folder in the renamed folder");
        compare(session.pendingCount, 1, "nothing staged into the new name");

        // A rename inside the renamed folder waits for Save, as for a
        // renamed playlist (0291d80fe).
        edits.renamePlaylist(pioneer, engine, "Crate/Only", "Solo", ["Crate", "Only"]);
        compare(settledEdits(edits), "\"Box\" is being renamed to \"Crate\". Save that first to rename \"Crate/Only\".");
        compare(session.pendingCount, 1);

        // By the new path: staged, and they land at Save.
        const onlyBefore = stickFixture.playlistTrackCountIn(stick, "rekordbox", "Box/Only");
        edits.addToPlaylist(pioneer, engine, "Crate/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "", "an add by the new path");
        edits.deletePlaylist(pioneer, engine, "Crate/Zed", ["Crate", "Zed"]);
        compare(settledEdits(edits), "", "a delete by the new path");
        compare(session.pendingCount, 3);
        saved(session);
        for (const library of pioneerOnly) {
            compare(under(library, "Crate"), "Crate/Only,Crate/Picked", "the delete landed in " + library);
            compare(stickFixture.playlistTrackCountIn(stick, library, "Crate/Only"), onlyBefore + 1,
                    "the add landed in " + library);
            compare(under(library, "Box"), "", "nothing left under the old name in " + library);
        }
        compare(under("engine", "Crate"), "Crate/Picked");
        compare(edits.lastSavedSummary, "3 playlists saved: 1 folder renamed, 1 track added, 1 deleted");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: where Engine has a plain playlist by the folder's name,
    // holding no others, it is not that folder: rekordbox's and OneLibrary's
    // folder are renamed, Engine's playlist keeps its name.
    function test_anEnginePlaylistOfTheFoldersNameIsNotRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneerOnly = ["rekordbox", "onelibrary"];
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Mix"], "mix.mp3").length > 0);
        for (const library of pioneerOnly) {
            verify(stickFixture.plantFolder(stick, "Mix", library), library);
        }
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Mix") >= 0);

        verify(edits.renameFolder(pioneer, engine, ["Mix"], "Max"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        for (const library of pioneerOnly) {
            compare(stickFixture.topLevelFoldersIn(stick, library).filter(f => f === "Mix" || f === "Max").join(","),
                    "Max", "renamed in " + library);
        }
        const inEngine = stickFixture.playlistsIn(stick, "engine");
        verify(inEngine.indexOf("Mix") >= 0 && inEngine.indexOf("Max") < 0,
               "Engine's playlist keeps its name: " + JSON.stringify(inEngine));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: a folder inside a folder renamed, with a folder inside
    // it: the playlist two levels down is edited by its new path, never
    // by its old one, in every library.
    function test_aNestedFolderIsRenamedWithWhatItHolds() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const files = stickFixture.plantPlaylist(stick, "Outer/Box/Sub/Leaf", all, 2, ["Outer", "Box", "Sub", "Leaf"]);
        compare(files.length, 2);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const count = (library, path) => library === "engine" ? stickFixture.enginePlaylistTrackIds(stick, path).length
            : stickFixture.playlistTrackCountIn(stick, library, path);
        const before = all.map(library => count(library, "Outer/Box/Sub/Leaf"));

        verify(edits.renameFolder(pioneer, engine, ["Outer", "Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        edits.removeFromPlaylist(pioneer, engine, "Outer/Box/Sub/Leaf", files[0], "T", ["Outer", "Box", "Sub", "Leaf"]);
        compare(settledEdits(edits), "\"Outer/Box/Sub/Leaf\" is in \"Outer/Box\", which waits to be renamed " +
                "\"Outer/Crate\": until you Save it is \"Outer/Crate/Sub/Leaf\". Edit it there, or Save first.");
        edits.deleteFolder(pioneer, engine, ["Outer", "Box", "Sub"], []);
        verify(edits.errorMessage.indexOf("which waits to be renamed \"Outer/Crate\"") > 0, edits.errorMessage);
        compare(session.pendingCount, 1, "nothing staged by the old path");

        edits.removeFromPlaylist(pioneer, engine, "Outer/Crate/Sub/Leaf", files[0], "T",
                                 ["Outer", "Crate", "Sub", "Leaf"]);
        compare(settledEdits(edits), "", "a remove by the new path");
        compare(session.pendingCount, 2);
        saved(session);
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Outer/Crate/Sub/Leaf") >= 0,
                   "renamed two levels up in " + library);
            // The fixture's Engine spells the files differently: it holds
            // none of them, so the remove is checked where they are.
            if (library !== "engine") {
                verify(before[all.indexOf(library)] === 2, "planted in " + library);
                compare(count(library, "Outer/Crate/Sub/Leaf"), 1, "the remove landed in " + library);
            }
            compare(stickFixture.playlistsIn(stick, library).filter(p => p.indexOf("Outer/Box") === 0).join(","), "",
                    "nothing left under the old name in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }
}
