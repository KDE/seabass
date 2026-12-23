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
// Against the real one, each case on a stick copy: tst_PlaylistFolderMoves,
// tst_PlaylistFolderMaking and tst_PlaylistFolderNames.
PlaylistFolderTestCase {
    id: testCase
    name: "PlaylistFolderEditing"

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

    function test_noStagedEditsLeaveTheRowsAsTheyAre() {
        const m = makeList();
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        verify(!row(m.list, "Solo").pendingMove);
        m.list.treeEdits = [{kind: "move", titles: ["Gone"], parent: [], before: ""}];
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
    }
}
