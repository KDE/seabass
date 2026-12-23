// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// What the tests of moving, making and renaming playlists and folders share:
// the rows, the drag by the pointer, the page's list wired to the real edit
// controller on a stick copy, and a save and its undo.
TestCase {
    id: testCase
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

    readonly property Component fakeScanComponent: Component {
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

    // ---- Dropping a row on "New Folder..." (#365) ----

    // A point on the "New Folder..." row, in the list's own coordinates,
    // where the row stands without the gap's shift of the footer.
    function newFolderPoint(list) {
        const row = findChild(list, "newFolderRow");
        verify(row !== null, "the New Folder row is there");
        const top = list.footerItem.y + row.y;
        return Qt.point(120, top + row.height / 2);
    }

    // ---- Against the real playlist edit controller, on a stick copy ----

    // tests/qml/ -> tests/fixtures/anonymized_library.
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    readonly property Component realEditsComponent: Component {
        PlaylistEditController {}
    }

    // Wired like the page: a drag asks the controller, the rows show what
    // it has staged.
    readonly property Component realListComponent: Component {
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

    readonly property Component signalSpy: Component {
        SignalSpy {}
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
}
