// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The playlist list, narrowed by name with searchQuery (Browse's sidebar
// filter, which filters nothing else: see FilterField in ScanPage.qml),
// delegated to PlaylistRowDelegate.qml (also used by the
// "This Playlist" ComboBox's own popup, so both pickers render
// identically). Used in two places in ScanPage.qml: always in the left
// Pane when the Matching panel is off, or inside
// a Drawer when it's on -- both instances share this one definition and
// both write to the same root.selectedPlaylistIndex, so switching
// playlists from either place stays in sync.
ListView {
    id: root
    // Not draggable when everything already fits, and not while the pointer
    // is down on a row that can be dragged away: the list would scroll under
    // the pointer (Qt 6.8 on macOS), and the row is dropped where the pointer
    // is.
    interactive: contentHeight > height && !rowHeld
    property bool rowHeld: false
    required property var scanController
    property string searchQuery: ""
    property int selectedIndex: 0
    signal playlistPicked(int index, string name)
    // The rows above the playlists that are no playlist, each with a
    // kind: "all" ("All tracks", picked as playlistPicked(0, ...)), then
    // whatever the host adds (Browse: "recordings", Own Recordings, picked
    // as fixedRowPicked). Always at the top in this order, whatever the
    // filter; never renamed or deleted. A fixed row may stand for a stick
    // playlist as well (`playlist`, Browse's Own Recordings for the
    // playlist of that name): that playlist is then this row and not
    // listed a second time below, and the row counts, changes, sums up
    // and takes dropped tracks and files as that playlist. Any other stick
    // playlist of a fixed row's name is a row of its own below them.
    property var fixedRows: [{kind: "all", name: "All tracks"}]
    readonly property int fixedRowCount: root.fixedRows.length
    function fixedKindAt(index) {
        return index >= 0 && index < root.fixedRowCount ? root.fixedRows[index].kind : "";
    }
    function fixedPlaylistAt(index) {
        return index >= 0 && index < root.fixedRowCount ? (root.fixedRows[index].playlist ?? "") : "";
    }
    // The stick playlists a fixed row stands for.
    readonly property var fixedPlaylists: root.fixedRows.map(row => row.playlist ?? "").filter(name => name.length > 0)
    // The fixed row shown, by kind; "" while a playlist is.
    property string shownFixedRow: root.shownPlaylist.length === 0 && root.shownFolder.length === 0
        && root.shownView.length === 0 ? "all" : ""
    // The folder whose tracks are shown (Browse's read only list of
    // everything under it), by path; "" for none. A folder is no playlist,
    // so shownPlaylist is empty while it is shown.
    property string shownFolder: ""
    // A folder row was picked: its path, and the playlists under it in the
    // players' order (the tree's, each folder's own first).
    signal folderPicked(string path, var playlists)
    // Where a row of treeRows stands in it now, -1 when it is gone: by its
    // place on the stick, as two rows may share a path (#324), and its
    // path, as after a new scan another row may stand in that place. A
    // folder still to be made has no place, and is the staged one of its
    // path.
    function rowIndexOf(row) {
        return root.treeRows.findIndex(r => r.stickIndex === row.stickIndex && r.path === row.path);
    }
    // The playlists under the folder at `row`, in the order of the tree.
    function playlistsUnder(row) {
        const rows = root.treeRows;
        const at = root.rowIndexOf(row);
        const found = [];
        for (let i = at + 1; at >= 0 && i < rows.length && rows[i].depth > row.depth; ++i) {
            if (rows[i].playlist) {
                found.push(rows[i].path);
            }
        }
        return found;
    }
    signal fixedRowPicked(string kind)

    // The lists made of the tracks' tags (#554, ScanController.viewsListed()):
    // "Artists" and "Albums", folders of names whose tracks are listed like a
    // playlist's. They stand between the fixed rows and the playlists, closed
    // to begin with, and after the playlists while a filter is on, so that a
    // playlist looked for comes first. No playlist and no part of the tree:
    // they take no drop, are not dragged, have no menu and no summary. A row
    // is known by its key, which starts with viewMark. A controller without
    // them lists none.
    readonly property string viewMark: "\u0001"
    // The view whose tracks are shown, by key; "" for none. Several My Tags
    // shown together (#369) are one key, and the row of each is marked.
    property string shownView: ""
    readonly property var shownViewParts: root.shownView.includes("\u001e" + root.viewMark)
        ? root.shownView.split("\u001e") : [root.shownView]
    // With Ctrl, `key` is what the row makes of the view shown: its tag beside
    // the others or taken out, "" when that was the last.
    signal viewPicked(string key)
    // A view's row was right-clicked or held.
    signal viewContextRequested(string key, Item row)
    // The rows by keyboard, where there are My Tags: Up and Down go from row
    // to row, Enter is a click, Ctrl+Enter and Ctrl+Space a Ctrl+click. Space
    // alone plays and pauses, as everywhere. An item of its own: the list is
    // a focus scope, and would hand the focus on to a button in it.
    property int keyboardRow: -1
    Item {
        id: rowKeys
        objectName: "playlistRowKeys"
        parent: root
        activeFocusOnTab: root.scanController.hasMyTags === true
        Accessible.role: Accessible.List
        Accessible.name: qsTr("Playlists and tags")
        function goTo(row) {
            root.keyboardRow = Math.max(0, Math.min(row, root.count - 1));
            root.positionViewAtIndex(root.keyboardRow, ListView.Contain);
        }
        onActiveFocusChanged: {
            if (activeFocus && (root.keyboardRow < 0 || root.keyboardRow >= root.count)) {
                goTo(root.currentIndex);
            }
        }
        Keys.onPressed: event => {
            const enter = event.key === Qt.Key_Return || event.key === Qt.Key_Enter;
            const ctrl = (event.modifiers & Qt.ControlModifier) !== 0;
            if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                goTo(root.keyboardRow + (event.key === Qt.Key_Up ? -1 : 1));
            } else if (enter || (ctrl && event.key === Qt.Key_Space)) {
                goTo(root.keyboardRow);
                root.forceLayout();
                const row = root.itemAtIndex(root.keyboardRow);
                if (row !== null && !event.isAutoRepeat) {
                    row.pickModifiers = event.modifiers;
                    row.picked();
                }
            } else {
                return;
            }
            event.accepted = true;
        }
    }
    // The folders of them that are open, for as long as the page is there:
    // thousands of names would otherwise stand before the playlists each
    // time Browse opens. One at the top at a time, so that opening "Albums"
    // does not leave it below every artist.
    property var openViews: []
    // A track dragged over from the list, or waiting for the card's answer:
    // the names fold away, as none of them takes it and the playlists that do
    // are below them. They, and the place in them, are back afterwards.
    property bool tracksDragged: false
    // The same for files dragged in from the computer. A rebuilt list lets go
    // of the drag until the pointer moves again, so it is over only when
    // nothing here has held it for a while, or at the drop.
    property bool filesDragged: false
    property var fileRow: null
    readonly property bool filesOver: root.fileRow !== null || edgeScrollDown.containsDrag || edgeScrollUp.containsDrag
        || (newPlaylistFileDropArea.containsDrag && newPlaylistFileDropArea.holdsFiles)
    onFilesOverChanged: {
        if (root.filesOver) {
            root.filesLetGo = false;
            fileDragEnd.stop();
            // Not inside the drag's own event: folding replaces the rows.
            Qt.callLater(root.noteFilesOver);
        } else {
            fileDragEnd.restart();
        }
    }
    function noteFilesOver() {
        if (root.filesOver) {
            fileDragEnd.stop();
            root.filesDragged = true;
        }
    }
    function noteFileRow(row, held) {
        if (held) {
            root.fileRow = row;
        } else if (root.fileRow === row) {
            root.fileRow = null;
        }
    }
    function noteFilesLetGo() {
        root.filesLetGo = true;
        fileDragEnd.restart();
    }
    // Dropped, not carried off: the rows let go of the files after that.
    property bool filesLetGo: false
    Timer {
        id: fileDragEnd
        objectName: "fileDragEnd"
        interval: root.filesLetGo ? 1 : 2000
        onTriggered: root.filesDragged = false
    }
    readonly property bool foldsViews: root.tracksDragged || root.filesDragged
    property bool viewsFolded: false
    property real unfoldedY: 0
    readonly property bool listsViews: typeof root.scanController.viewsListed === "function"
    readonly property var viewKeys: root.listsViews && root.scanController.viewsRevision >= 0
        ? Array.from(root.scanController.viewsListed(root.viewsFolded ? [] : root.openViews, root.searchQuery)) : []
    // High enough for the rows above the playlists ("Artists", "Albums" and
    // "My Tags" closed) and three playlists. Not by what is listed: what
    // takes its size from this does not move while a list is opened or
    // filtered.
    readonly property int rowHeight: 32
    readonly property int usableHeight: root.rowHeight * (root.fixedRowCount + 3
        + (root.listsViews ? (root.scanController.hasMyTags === true ? 3 : 2) : 0))
    function isViewKey(key) {
        return key.startsWith(root.viewMark);
    }
    function isViewOpen(key) {
        return root.filtering || (!root.viewsFolded && root.openViews.indexOf(key) >= 0);
    }
    // Whether a point of the list's viewport is over a view's row.
    function overAView(x, y) {
        const at = root.indexAt(x, y + root.contentY);
        return at >= 0 && root.isViewKey(root.model[at]);
    }
    // The covers of a list are the last read's.
    property int viewsRead: 0
    Connections {
        target: root.listsViews ? root.scanController : null
        function onPlaylistNamesChanged() { ++root.viewsRead; }
    }
    // Whether the view `key` is inside the folder of views `folder`.
    function viewIsIn(key, folder) {
        return key.startsWith(folder + "\u001f");
    }
    function pickView(key, add) {
        const row = root.scanController.viewRow(key);
        if (row.folder !== true) {
            root.viewPicked(add && typeof root.scanController.viewWith === "function"
                ? root.scanController.viewWith(root.shownView, key) : key);
            return;
        }
        // A filter holds them all open, as it does the playlists' folders.
        if (root.filtering) {
            return;
        }
        const others = root.openViews.filter(k => k !== key);
        if (root.openViews.indexOf(key) >= 0) {
            root.openViews = others;
        } else {
            root.openViews = others.filter(k => row.depth > 0 || k.includes("\u001f")).concat([key]);
        }
    }
    onFoldsViewsChanged: {
        if (root.foldsViews) {
            if (root.filtering || root.openViews.length === 0 || root.viewsFolded) {
                return;
            }
            // A playlist at the top of what is in sight stays there.
            const top = root.indexAt(1, root.contentY + 1);
            const held = top >= root.fixedRowCount + root.viewKeys.length ? top - root.viewKeys.length : -1;
            root.unfoldedY = root.contentY - root.originY;
            root.viewsFolded = true;
            if (held >= 0) {
                root.positionViewAtIndex(held + root.viewKeys.length, ListView.Beginning);
            } else {
                root.positionViewAtBeginning();
            }
        } else if (root.viewsFolded) {
            root.viewsFolded = false;
            root.forceLayout();
            root.contentY = root.originY + Math.max(0, Math.min(root.unfoldedY, root.contentHeight - root.height));
            // A playlist the drag was held over long enough is shown now.
            if (root.shownView.length === 0 && root.currentIndex >= 0) {
                root.positionViewAtIndex(root.currentIndex, ListView.Contain);
            }
        }
    }
    // The summary card's button was pressed: the summary page of that
    // playlist (index and name as playlistPicked gives them) or folder
    // (as folderPicked) is wanted.
    signal playlistPageRequested(int index, string name)
    signal folderPageRequested(string path, var playlists)
    // A playlist row's context menu was asked for ("All tracks" never
    // asks). Browse answers it with the playlist's menu.
    signal playlistContextRequested(string name, Item row)
    // A folder's menu: its path, its name and the playlists under it.
    signal folderContextRequested(string path, string name, var playlists, Item row)
    // ...and a fixed row's that stands for a playlist: no playlist menu
    // (it is not renamed or deleted), only what takes back what is staged
    // for it, which the host offers when there is any.
    signal fixedRowContextRequested(string kind, Item row)
    // Whether a playlist is staged for deletion; re-read when
    // pendingRevision moves.
    property var isPendingDelete: name => false
    // Whether a folder row (by its path in the list) is staged for
    // deletion; re-read when pendingRevision moves.
    property var isFolderPendingDelete: path => false
    // Whether a staged new playlist is made only where a library lacks
    // it (Own Recordings'), the others holding it already; re-read when
    // pendingRevision moves.
    property var isMadeWhereMissing: name => false
    property int pendingRevision: 0
    // Creating a playlist (Browse): the playlists staged to
    // be created, shown after the stick's, and a last row that asks for a
    // new one. Off, the list ends with the stick's playlists.
    property bool canCreate: false
    property var newPlaylists: []
    // Whether tracks are staged into or out of a playlist, and by how
    // many its count changes at Save (read again on pendingRevision).
    property var isEdited: name => false
    property var isRenamed: name => false
    property var trackCountChange: name => 0
    // The playlist the page shows, so a new one picked is marked current.
    property string shownPlaylist: ""
    // Dropping a dragged track on a playlist (Browse): the
    // rows that take one are every playlist but "All tracks", the one
    // shown and one staged for deletion. heldDropTarget stays marked while
    // the drag card asks what the drop should do.
    property bool trackDropsEnabled: false
    // The playlists the dragged track is in: the shown one takes no drop
    // when it is among them.
    property var droppedTrackPlaylists: []
    // The playlist a dragged track hovers right now, "" when none: the
    // page's drag card says what the drop will do there.
    property string hoveredDropTarget: ""
    function noteDropTarget(name, over) {
        if (over) {
            root.hoveredDropTarget = name;
        } else if (root.hoveredDropTarget === name) {
            root.hoveredDropTarget = "";
        }
    }
    property string heldDropTarget: ""
    signal trackDropped(string name)
    // Audio files dragged in from the computer (Browse's track import):
    // every playlist row takes them but one staged for deletion, "All
    // tracks" takes them for no playlist (filesDropped with ""), and the
    // empty part of the list and its last row take them for a playlist
    // still to be named (filesDroppedForNew). treeIndex: the row's place in
    // treeRows, -1 for none; two rows may show one path (#324).
    property bool fileDropsEnabled: false
    signal filesDropped(string name, var urls, int treeIndex)
    signal filesDroppedForNew(var urls)
    // A dragged track let go on the "New Playlist..." row or the empty
    // part of the list: a new playlist with that track in it (Browse).
    signal trackDroppedForNew()
    // Set while a dragged track is held over the "New Playlist..." row
    // (its own area is on top of the list's there): the row wears the
    // drop outline then too.
    property bool createRowHoldsTrack: false
    // Whether a point of the list's viewport (`x`, `y`, the DropArea's
    // own coordinates) is over one of the playlist rows rather than the
    // footer or the empty part below it: a track let go over a row is
    // that row's business (it takes the drop or refuses it), never a new
    // playlist's.
    function overARow(x, y) {
        const cy = y + root.contentY - root.originY;
        return cy >= 0 && root.footerItem !== null && cy < root.footerItem.y;
    }
    // Whether the list's own drop area takes a drag: each kind only where
    // its action is on (files where the import takes them, a track where
    // playlist rows take one). A track drag is the page's own card contract
    // only, not a system drag of the same type from elsewhere.
    function takesThisDrag(drag) {
        if (drag.hasUrls) {
            return root.fileDropsEnabled;
        }
        return root.trackDropsEnabled && drag.source !== null && drag.source !== undefined
            && drag.source.sourceId !== undefined;
    }
    DropArea {
        id: newPlaylistFileDropArea
        objectName: "newPlaylistFileDropArea"
        // The list itself, under its rows: theirs are on top of it.
        parent: root
        anchors.fill: parent
        z: -1
        enabled: root.canCreate && (root.fileDropsEnabled || root.trackDropsEnabled)
        keys: ["text/uri-list", "seabass/track"]
        // Files and not a track: what is held here now.
        property bool holdsFiles: false
        onEntered: drag => {
            holdsFiles = drag.hasUrls;
            drag.accepted = root.takesThisDrag(drag);
        }
        // A view takes no files: not for itself, and not for a new playlist.
        onPositionChanged: drag => {
            if (drag.hasUrls) {
                drag.accepted = !root.overAView(drag.x, drag.y);
            }
        }
        onDropped: drop => {
            if (drop.hasUrls) {
                root.noteFilesLetGo();
                if (root.overAView(drop.x, drop.y)) {
                    drop.accepted = false;
                    return;
                }
                drop.accept(Qt.CopyAction);
                root.filesDroppedForNew(drop.urls);
            } else if (!root.overARow(drop.x, drop.y)) {
                // Over a playlist row the row's own area took the drop
                // (or refused it): a track let go there is not for a new
                // playlist.
                drop.accept(Qt.CopyAction);
                root.trackDroppedForNew();
            }
        }
    }
    // Files held at the lower or upper edge of a list with more rows than
    // fit scroll it, so that every row and "New Playlist..." below
    // the last can be reached without letting go. An edge is a scroll
    // zone only while there is somewhere to scroll to: at the list's end
    // the rows under it take the drop again.
    readonly property real edgeScrollZone: 36
    readonly property real edgeScrollTop: root.originY
    readonly property real edgeScrollBottom: Math.max(root.originY, root.originY + root.contentHeight - root.height)
    function edgeScrollStep(direction) {
        root.contentY = Math.max(root.edgeScrollTop, Math.min(root.edgeScrollBottom, root.contentY + direction * 12));
    }
    DropArea {
        id: edgeScrollDown
        objectName: "edgeScrollDown"
        parent: root
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: root.edgeScrollZone
        z: 2
        enabled: root.fileDropsEnabled && root.contentY < root.edgeScrollBottom - 0.5
        keys: ["text/uri-list"]
    }
    DropArea {
        id: edgeScrollUp
        objectName: "edgeScrollUp"
        parent: root
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: root.edgeScrollZone
        z: 2
        enabled: root.fileDropsEnabled && root.contentY > root.edgeScrollTop + 0.5
        keys: ["text/uri-list"]
    }
    Timer {
        objectName: "edgeScrollTimer"
        interval: 16
        repeat: true
        running: edgeScrollDown.containsDrag || edgeScrollUp.containsDrag
        onTriggered: root.edgeScrollStep(edgeScrollDown.containsDrag ? 1 : -1)
    }
    // Spring-loaded playlists: a dragged track held over a row that takes
    // it for springLoadDelay opens that playlist (springLoaded) while the
    // drag goes on, so it can be dropped at its place there. Another row
    // starts the wait again; leaving the list stops it, and switches
    // nothing back. As long as a summary waits, by default: the row asks
    // for the same patience either way.
    property int springLoadDelay: 1500
    signal springLoaded(string name)
    onHoveredDropTargetChanged: {
        if (root.hoveredDropTarget.length > 0) {
            springTimer.restart();
        } else {
            springTimer.stop();
        }
    }
    Timer {
        id: springTimer
        objectName: "springLoadTimer"
        interval: root.springLoadDelay
        onTriggered: {
            // Not once the drop is made: the card asks what to do with it,
            // and the list stays as it was under the question.
            if (root.hoveredDropTarget.length > 0 && root.heldDropTarget.length === 0
                    && root.hoveredDropTarget !== root.shownPlaylist) {
                root.springLoaded(root.hoveredDropTarget);
            }
        }
    }
    // Tick boxes on the rows (Beat Grids & Waveforms): checkStateOf(name)
    // gives a row's state ("" for "All tracks"), read again when
    // checkRevision moves; a click asks with playlistCheckToggled.
    property bool checkable: false
    property var checkStateOf: name => Qt.Unchecked
    property var checkEnabledFor: name => true
    // Every box at once: off while what is ticked cannot change.
    property bool checksEnabled: true
    property int checkRevision: 0
    signal playlistCheckToggled(string name, bool checked)
    signal createRequested()
    signal newFolderRequested()
    // A dragged row was dropped on the "New Folder..." row: the titles of
    // the row dragged, and of the folder the new one goes into (the
    // dragged row's parent when that is a folder, else the top level).
    signal newFolderDropRequested(var titles, var parentTitles)
    // A playlist staged to be created was clicked.
    signal newPlaylistPicked(string name)
    // Hovering a playlist shows its summary (PlaylistSummaryPopup.qml),
    // "All tracks" the whole library's, after summaryDelay. One popup for
    // the whole list, made the first time it is needed and kept: the rows
    // only say when the pointer is on them, and the list puts the popup
    // beside the hovered one. With it open, another row held for
    // summarySwitchDelay moves it there, content and all, without closing
    // (a pointer travelling down the list passes rows by quicker than
    // that); off every row and out of the popup for summaryGrace, it
    // closes. A press or the wheel in a row closes it too, and it stays
    // shut over that row until the pointer has been elsewhere.
    // Switched off while the pointer is busy with something else, such as
    // dragging tracks onto a row.
    property bool summariesEnabled: true
    property int summaryDelay: 600
    property int summarySwitchDelay: 250
    property int summaryGrace: 200
    property string keyNotation: "camelot"
    // Set while the pointer has not moved since a drag ended or the rows
    // moved on under it: the row it rests on was not asked about, so no
    // summary opens or switches to it. summaryRestAt is where it rests
    // (null until a row has said).
    property bool summaryHeld: false
    property var summaryRestAt: null
    readonly property real summaryMoveSlack: Theme.scaled(3)
    // The row under the pointer that has a summary, or null.
    property Item summaryHoverRow: null
    // The row the popup stands beside, or is about to.
    property Item summaryRow: null
    // The row a press or the wheel dismissed the summary on.
    property Item summaryDismissedRow: null
    readonly property var summaryPopup: summaryLoader.item
    // Shown, or on its way in: not once it is on its way out.
    property bool summaryShown: false
    readonly property bool summaryPopupHovered: summaryLoader.item !== null && summaryLoader.item.hovered === true
    onSummaryPopupHoveredChanged: root.updateSummary()
    onSummariesEnabledChanged: root.updateSummary()
    onRowDraggingChanged: root.updateSummary()
    onContentYChanged: {
        if (root.summaryHoverRow !== null) {
            root.holdSummary(root.summaryHoverRow.hoverAt);
        }
    }
    function holdSummary(at) {
        root.summaryHeld = true;
        root.summaryRestAt = at === null ? null : Qt.point(at.x, at.y);
        summaryOpenTimer.stop();
        summarySwitchTimer.stop();
    }
    // Where a row has the pointer, in scene coordinates.
    function noteSummaryPointer(at) {
        // (0, 0): the row is hovered before it has been told where.
        if (!root.summaryHeld || (at.x === 0 && at.y === 0)) {
            return;
        }
        if (root.summaryRestAt === null) {
            // A copy: `at` itself would go on following the row's pointer.
            root.summaryRestAt = Qt.point(at.x, at.y);
        } else if (Math.abs(at.x - root.summaryRestAt.x) + Math.abs(at.y - root.summaryRestAt.y) > root.summaryMoveSlack) {
            root.summaryHeld = false;
            root.updateSummary();
        }
    }

    function noteSummaryHover(row, over) {
        if (over) {
            if (row !== root.summaryDismissedRow) {
                root.summaryDismissedRow = null;
            }
            root.summaryHoverRow = row;
        } else if (root.summaryHoverRow === row) {
            root.summaryHoverRow = null;
        }
        root.updateSummary();
    }
    function dismissSummary(row) {
        root.summaryDismissedRow = row;
        root.closeSummary();
    }
    function closeSummary() {
        summaryOpenTimer.stop();
        summarySwitchTimer.stop();
        summaryGraceTimer.stop();
        root.summaryShown = false;
        if (root.summaryPopup !== null) {
            root.summaryPopup.close();
        }
    }
    function updateSummary() {
        if (!root.summariesEnabled || root.rowDragging) {
            // The drag ends with the pointer wherever it let go.
            root.holdSummary(null);
            root.closeSummary();
            return;
        }
        const row = root.summaryHoverRow;
        const showing = root.summaryShown;
        if (row !== null && row !== root.summaryDismissedRow) {
            summaryGraceTimer.stop();
            if (root.summaryHeld) {
                summaryOpenTimer.stop();
                summarySwitchTimer.stop();
            } else if (!showing) {
                if (root.summaryRow !== row || !summaryOpenTimer.running) {
                    root.summaryRow = row;
                    summaryOpenTimer.restart();
                }
            } else if (row !== root.summaryRow) {
                summarySwitchTimer.restart();
            } else {
                summarySwitchTimer.stop();
            }
            return;
        }
        summaryOpenTimer.stop();
        summarySwitchTimer.stop();
        if (showing && !root.summaryPopupHovered) {
            summaryGraceTimer.restart();
        } else {
            summaryGraceTimer.stop();
        }
    }
    // The popup beside `row`, with its playlist's summary.
    function showSummaryFor(row) {
        root.summaryRow = row;
        summaryLoader.active = true;
        const center = row.mapToItem(root, 0, row.height / 2).y;
        root.summaryPopup.pageOffered = row.offersPage;
        root.summaryPopup.showPlaylist(row.folderOnly ? row.label : row.name, row.summaryFor(), center);
        if (!root.summaryShown) {
            root.summaryShown = true;
            root.summaryPopup.open();
        }
    }
    // The card's button: the summary page of the row the card stands
    // beside, and the card is done.
    function openSummaryPage() {
        const row = root.summaryRow;
        // Once per card: a second click while the card sinks out finds it
        // done (summaryRow stays set until the next card).
        if (!root.summaryShown || row === null || !row.offersPage) {
            return;
        }
        const index = row.folderOnly ? -1 : root.scanController.playlistNames.indexOf(row.modelData);
        // A playlist the list does not have has no page to go to; the card
        // stays.
        if (!row.folderOnly && index < 0) {
            return;
        }
        root.dismissSummary(row);
        if (row.folderOnly) {
            root.folderPageRequested(row.modelData, root.playlistsUnder(row.treeRow));
        } else {
            root.playlistPageRequested(index + 1, row.modelData);
        }
    }
    Timer {
        id: summaryOpenTimer
        interval: root.summaryDelay
        onTriggered: {
            if (root.summaryHoverRow !== null && root.summaryHoverRow === root.summaryRow) {
                root.showSummaryFor(root.summaryRow);
            }
        }
    }
    Timer {
        id: summarySwitchTimer
        interval: root.summarySwitchDelay
        onTriggered: {
            if (root.summaryHoverRow !== null) {
                root.showSummaryFor(root.summaryHoverRow);
            }
        }
    }
    Timer {
        id: summaryGraceTimer
        interval: root.summaryGrace
        onTriggered: root.closeSummary()
    }
    Loader {
        id: summaryLoader
        objectName: "summaryLoader"
        active: false
        sourceComponent: PlaylistSummaryPopup {
            parent: root
            notation: root.keyNotation
            onPageRequested: root.openSummaryPage()
        }
    }

    clip: true
    ScrollBar.vertical: BigScrollBar {}
    // The playlists staged to be created come right under "All tracks":
    // they are what is being put together, and at the end of a long
    // list they sat below the window's edge, where a track dragged in
    // from the right could not reach them.
    // A new playlist made only where a library lacks it (Own Recordings')
    // that the library shown has already is listed once, as the stick's
    // row; its controller refuses a rename or delete of it until Save.
    function listedAsTheSticks(name) {
        return root.pendingRevision >= 0 && root.isMadeWhereMissing(name)
            && root.scanController.playlistNames.indexOf(name) >= 0;
    }

    // The stick's playlists as a tree, in the order the players show them:
    // {path (the name shown), key (as scanned: what the closed folders are
    // remembered by), name (its own title), depth, folder, playlist,
    // parent}. A controller that publishes no tree (or a list of plain
    // names) gives a flat one, the full names at the top level.
    // Moves and new folders staged but not saved (the playlist edit
    // controller's stagedTreeEdits(): {kind: "move", titles, parent,
    // before} and {kind: "folder", name, parent}) are replayed over it, so the list
    // shows the tree as Save will leave it. A moved row keeps its path (the
    // name the rest of the page knows it by) and its key, and is marked
    // `moved`; a folder still to be made is marked `staged`.
    // A folder made and saved in this session stays a folder: an empty
    // Engine folder reads back as a playlist, since Engine keeps no folder
    // flag (read again on pendingRevision).
    property var treeEdits: []
    property var madeAsFolder: name => false
    // The rows as they stand on the stick (renames shown), before the
    // staged moves and new folders: each row keeps its key in treeRows,
    // and its place here as `stickIndex` (two rows may share a key).
    readonly property var stickRows: {
        const rows = root.scanController.playlistTreeRows ?? [];
        const listed = rows.length > 0 ? rows : (root.scanController.playlistNames ?? []).map(n => ({
            path: n, key: n, name: n, depth: 0, folder: false, playlist: true, parent: ""
        }));
        return listed.map((row, i) => Object.assign({}, row, {stickIndex: i},
            root.pendingRevision >= 0 && !row.folder && root.madeAsFolder(row.path)
                ? {folder: true, playlist: false} : {}));
    }
    readonly property var treeRows: root.applyTreeEdits(root.stickRows, root.treeEdits)
    function applyTreeEdits(rows, edits) {
        if (!edits || edits.length === 0) {
            return rows;
        }
        const roots = [];
        const stack = [];
        for (const row of rows) {
            const node = {row: row, children: []};
            stack.length = Math.min(stack.length, row.depth);
            (stack.length > 0 ? stack[stack.length - 1].children : roots).push(node);
            stack.push(node);
        }
        // The node a list of titles from the top level names, and the
        // siblings it stands among.
        const locate = titles => {
            let level = roots;
            let found = null;
            for (const title of titles) {
                found = level.find(n => n.row.name === title) ?? null;
                if (found === null) {
                    return null;
                }
                level = found.children;
            }
            return found === null ? null : {node: found, siblings: found === null ? null : siblingsOf(titles)};
        };
        const siblingsOf = titles => {
            let level = roots;
            for (let i = 0; i < titles.length - 1; ++i) {
                level = level.find(n => n.row.name === titles[i]).children;
            }
            return level;
        };
        const holds = (node, other) => node === other || node.children.some(c => holds(c, other));
        for (const edit of edits) {
            if (edit.kind === "order") {
                // A folder's new order (#384): its children sorted as Save
                // sorts them in each library, a child the order lacks
                // right after the one it followed; the row dragged is
                // marked moved.
                const parentTitles = edit.parent ?? [];
                let level = roots;
                if (parentTitles.length > 0) {
                    const target = locate(parentTitles);
                    if (target === null) {
                        continue;
                    }
                    level = target.node.children;
                }
                const sorted = root.orderFollowing(edit.order ?? [], level.map(n => n.row.name)).map(i => level[i]);
                level.splice(0, level.length, ...sorted);
                const dragged = level.find(n => n.row.name === edit.dragged);
                if (dragged !== undefined) {
                    dragged.row = Object.assign({}, dragged.row, {moved: true});
                }
                continue;
            }
            if (edit.kind === "folder") {
                // Last in the folder it is made in (its parent's titles),
                // or at the top level; not shown when that folder is gone.
                const parentTitles = edit.parent ?? [];
                let level = roots;
                if (parentTitles.length > 0) {
                    const target = locate(parentTitles);
                    if (target === null) {
                        continue;
                    }
                    level = target.node.children;
                }
                const path = parentTitles.concat([edit.name]).join("/");
                level.push({row: {path: path, key: path, name: edit.name, depth: 0, folder: true,
                                  playlist: false, parent: "", staged: true}, children: []});
                continue;
            }
            const source = locate(edit.titles);
            if (source === null) {
                continue;
            }
            let into = roots;
            if (edit.parent.length > 0) {
                const target = locate(edit.parent);
                if (target === null || holds(source.node, target.node)) {
                    continue;
                }
                into = target.node.children;
            }
            source.siblings.splice(source.siblings.indexOf(source.node), 1);
            const at = edit.before.length > 0 ? into.findIndex(n => n.row.name === edit.before) : -1;
            into.splice(at < 0 ? into.length : at, 0, source.node);
            source.node.row = Object.assign({}, source.node.row, {moved: true});
        }
        const out = [];
        const flatten = (nodes, depth, parentPath) => {
            for (const n of nodes) {
                out.push(Object.assign({}, n.row, {depth: depth, parent: parentPath}));
                flatten(n.children, depth + 1, n.row.path);
            }
        };
        flatten(roots, 0, "");
        return out;
    }
    // domain::orderFollowing on titles: the places in `held`, in the order
    // of `shown`, each once. A title `shown` lacks stays right after the
    // one it followed (or first); one held more often than shown goes
    // after the last shown copy.
    function orderFollowing(shown, held) {
        const placesOf = new Map();
        shown.forEach((title, i) => {
            if (!placesOf.has(title)) {
                placesOf.set(title, []);
            }
            placesOf.get(title).push(i);
        });
        const used = new Map();
        const first = [];
        const at = shown.map(() => []);
        let last = first;
        for (let i = 0; i < held.length; ++i) {
            const places = placesOf.get(held[i]);
            if (places !== undefined) {
                const nth = used.get(held[i]) ?? 0;
                if (nth < places.length) {
                    used.set(held[i], nth + 1);
                    last = at[places[nth]];
                } else {
                    at[places[places.length - 1]].push(i);
                    continue;
                }
            }
            last.push(i);
        }
        return first.concat(...at);
    }
    readonly property var treeRowByPath: {
        const byPath = new Map();
        for (const row of root.treeRows) {
            byPath.set(row.path, row);
        }
        return byPath;
    }
    // Whether the list has any folder.
    readonly property bool hasFolders: root.treeRows.some(row => row.folder || row.depth > 0)
    readonly property bool filtering: root.searchQuery.length > 0
    // The folders the user closed (by key); while a filter is on every
    // folder is held open and this is left as it is.
    readonly property var closedFolders: new Set(root.scanController.collapsedPlaylistFolders ?? [])
    function isFolderOpen(row) {
        return root.filtering || !root.closedFolders.has(row.key);
    }
    // The tree rows to list, by their place in treeRows: two rows may show
    // one path (a staged rename puts a playlist where another's title
    // spells the same), so a row is never found by its path. Unfiltered:
    // every row but those inside a closed folder. Filtered: every row
    // whose path holds the query, searched through closed folders too,
    // and the folders above them; a folder without a match is left out.
    readonly property var treeShown: {
        const rows = root.treeRows;
        const out = [];
        if (!root.filtering) {
            let hiddenBelow = -1;
            for (let i = 0; i < rows.length; ++i) {
                const row = rows[i];
                if (hiddenBelow >= 0 && row.depth > hiddenBelow) {
                    continue;
                }
                hiddenBelow = -1;
                out.push(i);
                if (row.folder && root.closedFolders.has(row.key)) {
                    hiddenBelow = row.depth;
                }
            }
            return out;
        }
        const query = root.searchQuery.toLowerCase();
        const keep = new Array(rows.length).fill(false);
        const above = [];
        for (let i = 0; i < rows.length; ++i) {
            above.length = rows[i].depth;
            if (rows[i].path.toLowerCase().includes(query)) {
                keep[i] = true;
                for (const j of above) {
                    keep[j] = true;
                }
            }
            above.push(i);
        }
        for (let i = 0; i < rows.length; ++i) {
            if (keep[i]) {
                out.push(i);
            }
        }
        return out;
    }
    // The shown playlist's folders, by path: a closed one among them
    // wears the current row's outline, quieter.
    readonly property var shownFolders: {
        const folders = new Set();
        const rows = root.treeRows;
        const at = rows.findIndex(row => row.path === root.shownPlaylist);
        if (at < 0 || root.shownPlaylist.length === 0) {
            return folders;
        }
        let depth = rows[at].depth;
        for (let i = at - 1; i >= 0 && depth > 0; --i) {
            if (rows[i].depth < depth) {
                folders.add(rows[i].path);
                depth = rows[i].depth;
            }
        }
        return folders;
    }
    // A folder row: it opens or closes, and its tracks are the list.
    function pickFolder(row) {
        root.toggleFolder(row);
        root.folderPicked(row.path, root.playlistsUnder(row));
    }
    // Opens or closes a folder and remembers it. Not while a filter holds
    // every folder open: the remembered state stays as it was.
    function toggleFolder(row) {
        if (root.filtering || !row.folder) {
            return;
        }
        root.scanController.setPlaylistFolderCollapsed(row.key, root.closedFolders.has(row.key) ? false : true);
    }
    // The playlist shown moved into a closed folder (a pick, a staged new
    // playlist found again): that folder, and those above it, open and
    // stay open. Not on any other change, so a folder the user closed over
    // the playlist shown stays closed across a scan.
    onShownPlaylistChanged: {
        const rows = root.treeRows;
        const at = root.shownPlaylist.length > 0 ? rows.findIndex(row => row.path === root.shownPlaylist) : -1;
        let depth = at >= 0 ? rows[at].depth : 0;
        for (let i = at - 1; i >= 0 && depth > 0; --i) {
            if (rows[i].depth < depth) {
                depth = rows[i].depth;
                if (rows[i].folder && root.closedFolders.has(rows[i].key)) {
                    root.scanController.setPlaylistFolderCollapsed(rows[i].key, false);
                }
            }
        }
    }

    // Moving a playlist or folder by dragging its row (Browse): the host
    // sets treeDragEnabled; the rows are the tree only while no filter
    // narrows the list, so a filter turns it off. A drop onto the middle of
    // a folder row puts the row last in that folder (the folder wears the
    // accent outline), a drop at the edge of a row puts it before or after
    // that row in the row's own folder (a faded copy of the row opens a
    // gap there, at the depth it goes in, the rows below it a row lower,
    // like a track dragged to reorder the track list). The list only says what was asked, with
    // treeMoveRequested(titles, parentTitles, beforeSibling), and the host
    // stages it and shows a refusal. Dropped where it already is, or into
    // itself, it asks nothing.
    property bool treeDragEnabled: false
    readonly property bool canMoveTree: root.treeDragEnabled && !root.filtering
    signal treeMoveRequested(var titles, var parentTitles, string beforeSibling)
    // A drop among the rows of the row's own folder puts that folder in
    // a new order (#384): its children's titles as they stand after the
    // drop, and the row dragged. A drop between two rows of another
    // folder asks for the move and that folder's new order in one.
    signal treeOrderRequested(var parentTitles, var orderTitles, string draggedTitle)
    signal treeMoveInOrderRequested(var titles, var parentTitles, var orderTitles)
    // The tree row being dragged (null when none), and what a drop at the
    // pointer would do now (null: nothing): {intoPath: the folder it goes
    // into when the pointer is on its middle, else "", parentTitles,
    // before, lineY (content: where the gap opens), lineDepth, rowHeight}.
    property var dragRow: null
    property var dropPlan: null
    readonly property bool rowDragging: root.dragRow !== null
    property point dragPoint: Qt.point(0, 0)

    function titlesAt(rows, index) {
        const titles = [];
        let depth = rows[index].depth;
        titles.push(rows[index].name);
        for (let i = index - 1; i >= 0 && depth > 0; --i) {
            if (rows[i].depth < depth) {
                titles.unshift(rows[i].name);
                depth = rows[i].depth;
            }
        }
        return titles;
    }
    function subtreeEnd(rows, index) {
        let end = index + 1;
        while (end < rows.length && rows[end].depth > rows[index].depth) {
            ++end;
        }
        return end;
    }
    // The places in `rows` of the children of the folder `parentTitles`
    // names (empty: the top level), found by titles level by level;
    // null when there is no such folder.
    function childIndexes(rows, parentTitles) {
        let from = 0;
        let end = rows.length;
        for (let depth = 0; depth < parentTitles.length; ++depth) {
            let at = -1;
            for (let i = from; i < end; ++i) {
                if (rows[i].depth === depth && rows[i].name === parentTitles[depth]) {
                    at = i;
                    break;
                }
            }
            if (at < 0) {
                return null;
            }
            from = at + 1;
            end = root.subtreeEnd(rows, at);
        }
        const out = [];
        for (let i = from; i < end; ++i) {
            if (rows[i].depth === parentTitles.length) {
                out.push(i);
            }
        }
        return out;
    }
    // The titles of the children of `parentTitles` once the row at
    // `index` is dropped there before the child `before` (empty: last);
    // null when that folder is not found.
    function orderAfterDrop(rows, index, parentTitles, before) {
        const kids = root.childIndexes(rows, parentTitles);
        if (kids === null) {
            return null;
        }
        const names = kids.filter(i => i !== index).map(i => rows[i].name);
        const at = before.length > 0 ? names.indexOf(before) : -1;
        names.splice(at < 0 ? names.length : at, 0, rows[index].name);
        return names;
    }
    function nextSiblingName(rows, index) {
        const end = root.subtreeEnd(rows, index);
        return end < rows.length && rows[end].depth === rows[index].depth ? rows[end].name : "";
    }
    // What a drop of `source` would do with the pointer at content height
    // y, or null.
    function planDrop(source, y) {
        const rows = root.treeRows;
        const si = root.rowIndexOf(source);
        const at = root.indexAt(root.width / 2, y);
        const item = at >= root.fixedRowCount ? root.itemAtIndex(at) : null;
        if (si >= 0 && at < 0) {
            // Over "New Folder..." the drop asks for a new folder holding
            // the row, not for a move to the end of the top level.
            return root.planOverNewFolderRow(rows, si, y) ?? root.planDropBelowTheRows(rows, si, y);
        }
        if (si < 0 || item === null || item === undefined || item.treeRow === undefined || item.isNew) {
            return null;
        }
        const ti = item.treeIndex;
        if (ti < 0) {
            return null;
        }
        // Never into itself or what it holds.
        if (ti >= si && ti < root.subtreeEnd(rows, si)) {
            return null;
        }
        const target = rows[ti];
        const f = (y - item.y) / item.height;
        let parentIndex = -1;
        let before = "";
        let lineDepth = target.depth;
        let lineY = item.y;
        let into = "";
        const open = target.folder && root.isFolderOpen(target);
        const hasChildren = ti + 1 < rows.length && rows[ti + 1].depth > target.depth;
        const after = () => {
            lineY = item.y + item.height;
            before = root.nextSiblingName(rows, ti);
        };
        const parentOf = i => {
            for (let j = i - 1; j >= 0; --j) {
                if (rows[j].depth < rows[i].depth) {
                    return j;
                }
            }
            return -1;
        };
        if (target.folder && f >= 0.25 && f <= 0.75) {
            parentIndex = ti;
            into = target.path;
            lineDepth = target.depth + 1;
        } else if (f < (target.folder ? 0.25 : 0.5)) {
            parentIndex = parentOf(ti);
            before = target.name;
        } else if (open && hasChildren) {
            parentIndex = ti;
            before = rows[ti + 1].name;
            lineDepth = target.depth + 1;
            lineY = item.y + item.height;
        } else {
            parentIndex = parentOf(ti);
            after();
        }
        const parentTitles = parentIndex < 0 ? [] : root.titlesAt(rows, parentIndex);
        const sourceParent = parentOf(si) < 0 ? [] : root.titlesAt(rows, parentOf(si));
        if (parentTitles.join("\u001f") === sourceParent.join("\u001f")
                && (before === source.name || before === root.nextSiblingName(rows, si))) {
            return null;
        }
        return {intoPath: into, intoRow: into.length > 0 ? target : null, parentTitles: parentTitles, before: before, lineY: lineY, lineDepth: lineDepth,
                rowHeight: item.height};
    }
    // A drop below the last row, in the empty part of the list: the row
    // goes last at the top level. This is how a row leaves an open folder
    // that is itself last at the top level, as no gap between rows is
    // left below it. Null when the last row is not a playlist row, or the
    // row dragged is last at the top level already.
    function planDropBelowTheRows(rows, si, y) {
        const last = root.count - 1;
        const item = last >= root.fixedRowCount ? root.itemAtIndex(last) : null;
        if (item === null || item === undefined || item.treeRow === undefined || y < item.y + item.height) {
            return null;
        }
        if (rows[si].depth === 0 && root.nextSiblingName(rows, si).length === 0) {
            return null;
        }
        return {intoPath: "", parentTitles: [], before: "", lineY: item.y + item.height, lineDepth: 0,
                rowHeight: item.height};
    }
    // The "New Folder..." row of the footer, found there as an id in the
    // footer's own scope is no part of this one.
    readonly property Item newFolderFooterRow: {
        const footer = root.footerItem;
        if (footer === null) {
            return null;
        }
        for (const child of footer.children) {
            if (child.objectName === "newFolderRow") {
                return child;
            }
        }
        return null;
    }
    // A drop on the "New Folder..." row: a new folder holding the row
    // dragged, made where that row was (its parent when that is a folder;
    // a playlist holding tracks cannot hold a folder, so then at the top
    // level). Null when the pointer is not on that row, or creating and
    // moving are not both on.
    function planOverNewFolderRow(rows, si, y) {
        if (!root.canCreate || !root.canMoveTree || root.dragRow === null) {
            return null;
        }
        const footer = root.footerItem;
        const row = root.newFolderFooterRow;
        if (footer === null || row === null || !row.visible) {
            return null;
        }
        // Where the row stands without the gap's shift of the footer: the
        // plan itself closes the gap, so the row is read where it stands.
        const top = footer.y + row.y;
        if (y < top || y > top + row.height) {
            return null;
        }
        const titles = root.titlesAt(rows, si);
        let parentTitles = titles.slice(0, titles.length - 1);
        const parent = root.treeRowByPath.get(parentTitles.join("/"));
        if (parentTitles.length > 0 && (parent === undefined || !parent.folder || parent.playlist)) {
            parentTitles = [];
        }
        return {intoNewFolder: true, intoPath: "", parentTitles: parentTitles, before: "",
                lineY: top, lineDepth: 0, rowHeight: row.height};
    }
    function beginRowDrag(row) {
        root.dragRow = row ?? null;
        root.dropPlan = null;
        root.folderToOpen = null;
        root.closeSummary();
    }
    function moveRowDrag(scenePosition) {
        if (root.dragRow === null) {
            return;
        }
        const p = root.mapFromItem(null, scenePosition.x, scenePosition.y);
        root.dragPoint = p;
        // Off the list, nothing is dropped.
        if (!root.canMoveTree || p.x < 0 || p.y < 0 || p.x > root.width || p.y > root.height) {
            root.dropPlan = null;
            return;
        }
        let y = p.y + root.contentY;
        const plan = root.dropPlan;
        // Below the rows (over the footer) the pointer is read where it
        // stands: the plans there are made against the rows and the footer
        // as they stand without a gap.
        const rowsBottom = root.contentHeight - (root.footerItem !== null ? root.footerItem.height : 0);
        const gapOpen = plan !== null && plan.intoPath.length === 0 && plan.intoNewFolder !== true;
        // A gap above the last row pushes that row a row down, past where
        // the rows end without it: the pointer over it there is still over
        // that row, not below the rows.
        const shownBottom = rowsBottom + (gapOpen && plan.lineY < rowsBottom ? plan.rowHeight : 0);
        if (gapOpen && y < shownBottom) {
            // The gap is open: the rows below it sit a row lower, so the
            // pointer there is over the row a row above; over the gap
            // itself the plan stays (the same way the track list does it).
            // Unless the gap pushed the row below it out of the list (the
            // last row of a full list, as a new folder is): that row is
            // then out of reach, so over the gap the pointer is read
            // against the rows where they stand without it.
            const pushedOut = plan.lineY + 2 * plan.rowHeight > root.contentY + root.height;
            if (y >= plan.lineY + plan.rowHeight) {
                y -= plan.rowHeight;
            } else if (y >= plan.lineY && !pushedOut) {
                return;
            }
        }
        root.dropPlan = root.planDrop(root.dragRow, y);
    }
    // How far a row (or the footer) at content height y moves down for the
    // open gap.
    function gapShiftFor(y) {
        const plan = root.dropPlan;
        return plan !== null && plan.intoPath.length === 0 && plan.intoNewFolder !== true && y >= plan.lineY
            ? plan.rowHeight : 0;
    }
    // Escape puts the drag away: nothing is dropped.
    function cancelRowDrag() {
        root.dragRow = null;
        root.dropPlan = null;
    }
    Shortcut {
        sequence: "Escape"
        enabled: root.rowDragging
        onActivated: root.cancelRowDrag()
    }
    function endRowDrag() {
        const row = root.dragRow;
        const plan = root.dropPlan;
        root.dragRow = null;
        root.dropPlan = null;
        if (row === null || plan === null || !root.canMoveTree) {
            return;
        }
        const rows = root.treeRows;
        const at = root.rowIndexOf(row);
        if (at < 0) {
            return;
        }
        const titles = root.titlesAt(rows, at);
        // Dropped on "New Folder...": the host asks for the new folder's
        // name and stages the folder and the move into it.
        if (plan.intoNewFolder === true) {
            root.newFolderDropRequested(titles, plan.parentTitles);
            return;
        }
        // The folder it goes into opens, so the row dropped is not lost
        // from sight: once the host has staged the move (it shows among
        // treeEdits), not on a refusal.
        if (plan.intoPath.length > 0) {
            const folder = plan.intoRow;
            if (folder && root.closedFolders.has(folder.key)) {
                root.folderToOpen = {key: folder.key, titles: titles, parent: plan.parentTitles,
                                     count: root.stagedMoveCount(titles, plan.parentTitles)};
            }
        }
        // Within its own folder: that folder's new order. Between two rows
        // of another folder: moved in, then that folder's new order. On a
        // folder's middle or last in another folder: a move, last.
        const sourceParent = titles.slice(0, titles.length - 1);
        const sameParent = sourceParent.join("\u001f") === plan.parentTitles.join("\u001f");
        if (sameParent || plan.before.length > 0) {
            const order = root.orderAfterDrop(rows, at, plan.parentTitles, plan.before);
            if (order !== null) {
                if (sameParent) {
                    root.treeOrderRequested(plan.parentTitles, order, titles[titles.length - 1]);
                } else {
                    root.treeMoveInOrderRequested(titles, plan.parentTitles, order);
                }
                return;
            }
        }
        root.treeMoveRequested(titles, plan.parentTitles, plan.before);
    }
    // A closed folder a drop goes into, waiting for the move to be staged:
    // {key, titles, parent, count (such moves staged before the drop)}.
    property var folderToOpen: null
    function stagedMoveCount(titles, parent) {
        const same = (a, b) => (a ?? []).join("\u001f") === b.join("\u001f");
        return (root.treeEdits ?? []).filter(e => e.kind === "move" && same(e.titles, titles)
                                             && same(e.parent, parent)).length;
    }
    // The new folders staged so far, by path: one staged since opens the
    // folders it is made in, so it is in sight. Not again later, so a
    // folder the user closes over it stays closed.
    property var stagedFoldersSeen: []
    // Opens the folders the titles name from the top level down, found in
    // the rows by their titles (a staged move may have taken one there).
    function openFolders(titles) {
        const rows = root.treeRows;
        let from = 0;
        let end = rows.length;
        for (let depth = 0; depth < titles.length; ++depth) {
            let at = -1;
            for (let i = from; i < end; ++i) {
                if (rows[i].depth === depth && rows[i].name === titles[depth]) {
                    at = i;
                    break;
                }
            }
            if (at < 0) {
                return;
            }
            if (rows[at].folder && root.closedFolders.has(rows[at].key)) {
                root.scanController.setPlaylistFolderCollapsed(rows[at].key, false);
            }
            from = at + 1;
            end = root.subtreeEnd(rows, at);
        }
    }
    onTreeEditsChanged: {
        const folders = (root.treeEdits ?? []).filter(e => e.kind === "folder");
        const seen = folders.map(e => (e.parent ?? []).concat([e.name]).join("/"));
        for (let i = 0; i < folders.length; ++i) {
            if (root.stagedFoldersSeen.indexOf(seen[i]) < 0 && (folders[i].parent ?? []).length > 0) {
                root.openFolders(folders[i].parent);
            }
        }
        root.stagedFoldersSeen = seen;
        const wait = root.folderToOpen;
        if (wait !== null && root.stagedMoveCount(wait.titles, wait.parent) > wait.count) {
            root.folderToOpen = null;
            if (root.closedFolders.has(wait.key)) {
                root.scanController.setPlaylistFolderCollapsed(wait.key, false);
            }
        }
    }
    // Where it goes: a faded copy of the row dragged in the gap, at the
    // depth it goes in. It takes no mouse input and is no part of the model.
    Rectangle {
        id: dropGhost
        objectName: "playlistDropGhost"
        parent: root.contentItem
        z: 5
        readonly property bool shown: root.dropPlan !== null && root.dropPlan.intoPath.length === 0
            && root.dropPlan.intoNewFolder !== true && root.dragRow !== null
        readonly property int depth: shown ? root.dropPlan.lineDepth : 0
        visible: shown
        enabled: false
        x: 0
        y: shown ? root.dropPlan.lineY : 0
        width: root.width
        height: shown ? root.dropPlan.rowHeight : 0
        radius: Theme.cornerRadius
        color: Theme.rowHover
        border.color: Theme.accent
        border.width: 1
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: Theme.rowSpacing + dropGhost.depth * Theme.iconSizeSmall
            anchors.rightMargin: Theme.rowSpacing
            spacing: Theme.rowSpacing
            opacity: 0.45
            PlaylistThumbnail {
                objectName: "playlistDropGhostThumbnail"
                visible: root.dragRow !== null && !root.dragRow.folder
                Layout.preferredWidth: implicitWidth
                Layout.preferredHeight: implicitHeight
                Layout.alignment: Qt.AlignVCenter
                source: root.dragRow !== null ? ((root.scanController.playlistThumbnails || {})[root.dragRow.path] ?? "") : ""
            }
            SeabassIcon {
                objectName: "playlistDropGhostIcon"
                visible: root.dragRow !== null && root.dragRow.folder
                Layout.preferredWidth: Theme.iconSizeSmall
                Layout.preferredHeight: Theme.iconSizeSmall
                Layout.alignment: Qt.AlignVCenter
                iconName: "folder"
                size: Theme.iconSizeSmall * 0.75
                color: Theme.textMuted
            }
            Label {
                textFormat: Text.PlainText
                objectName: "playlistDropGhostName"
                Layout.fillWidth: true
                elide: Text.ElideRight
                text: root.dragRow !== null ? root.dragRow.name : ""
            }
        }
    }
    Rectangle {
        objectName: "playlistDragGhost"
        z: 6
        visible: root.rowDragging
        parent: root
        x: Math.min(root.dragPoint.x + 12, root.width - width)
        y: root.dragPoint.y + 8
        width: ghostLabel.implicitWidth + 16
        height: ghostLabel.implicitHeight + 8
        radius: Theme.cornerRadius
        color: Theme.rowHover
        border.color: Theme.accent
        Label {
            textFormat: Text.PlainText
            id: ghostLabel
            anchors.centerIn: parent
            text: root.dragRow !== null ? root.dragRow.name : ""
        }
    }

    model: root.fixedRows.map(row => row.name)
        .concat(root.filtering ? [] : root.viewKeys)
        .concat(root.stagedListed)
        .concat(root.treeListed.map(i => root.treeRows[i].path))
        .concat(root.filtering ? root.viewKeys : [])
    // The playlists staged to be created that are listed.
    readonly property var stagedListed: {
        const query = root.searchQuery.toLowerCase();
        const staged = root.canCreate ? root.newPlaylists.filter(name => !root.listedAsTheSticks(name)
                                                                   && root.fixedPlaylists.indexOf(name) < 0) : [];
        return root.filtering ? staged.filter(name => name.toLowerCase().includes(query)) : staged;
    }
    // The tree rows listed, by their place in treeRows: those shown but a
    // playlist a fixed row stands for. They are the last rows of the list,
    // but for the views a filter finds.
    readonly property var treeListed: root.treeShown.filter(i => root.fixedPlaylists.indexOf(root.treeRows[i].path) < 0)
    // The place in treeRows of the list's row at index, -1 for a fixed row,
    // a view or a staged new playlist.
    function treeIndexAt(index) {
        const at = index - (root.model.length - root.treeListed.length - (root.filtering ? root.viewKeys.length : 0));
        return at >= 0 && at < root.treeListed.length ? root.treeListed[at] : -1;
    }
    // A fixed row shown is that row: the filter never hides one.
    // Unfiltered, the row selectedIndex names, as always (it counts "All
    // tracks" as the one row before the stick's playlists). Filtered, the
    // row of the playlist shown, found by name below the fixed rows in
    // the list as it is narrowed, or none (-1) while the filter hides it;
    // clearing the filter changes searchQuery, so selectedIndex is taken
    // again (#106). With folders the rows are not the playlists' places
    // any more: found by name, none while a closed folder holds it.
    currentIndex: {
        // Taken again whenever the rows change, as the view moves its
        // current index itself when its model is replaced.
        const rows = root.model;
        const fixed = root.fixedRows.findIndex(row => row.kind === root.shownFixedRow);
        if (fixed >= 0) {
            return fixed;
        }
        if (root.shownView.length > 0) {
            // Of several, the one added last: where the pointer is.
            return rows.indexOf(root.shownViewParts[root.shownViewParts.length - 1]);
        }
        // A playlist a fixed row stands for is not among the rows, and
        // the places after it are not selectedIndex's: found by name.
        if (!root.filtering && root.fixedPlaylists.length === 0 && !root.hasFolders) {
            return root.selectedIndex > 0 ? root.selectedIndex + root.fixedRowCount - 1 + root.viewKeys.length
                : root.selectedIndex;
        }
        if (root.shownFolder.length > 0) {
            return rows.indexOf(root.shownFolder, root.fixedRowCount);
        }
        return root.shownPlaylist.length > 0 ? rows.indexOf(root.shownPlaylist, root.fixedRowCount) : -1;
    }

    delegate: PlaylistRowDelegate {
        // index isn't redeclared here -- PlaylistRowDelegate's own root
        // already declares it as required, and the delegate model injects
        // it there directly; redeclaring it in this derived scope shadows
        // that slot instead of filling it, leaving the *base* class's own
        // required `index` permanently unsatisfied and the whole item
        // silently refusing to render (exactly what broke this list AND
        // the This Playlist combo's popup, which reuses this same
        // delegate the same broken way).
        required property string modelData
        // What the row is of the views, null for every other row.
        readonly property bool isView: root.isViewKey(modelData)
        readonly property var view: isView && root.scanController.viewsRevision >= 0 && root.viewsRead >= 0
            ? root.scanController.viewRow(modelData) : null
        name: isView ? (view?.name ?? "") : modelData
        // The tree row the path is, none for a fixed row or a staged new
        // playlist, which are no part of the stick's tree.
        readonly property int treeIndex: isFixed || isNew || isView ? -1 : root.treeIndexAt(index)
        readonly property var treeRow: treeIndex >= 0 ? root.treeRows[treeIndex] : undefined
        // A folder that holds no tracks of its own: a row to open and
        // close, no playlist.
        readonly property bool folderOnly: treeRow !== undefined && treeRow.folder && !treeRow.playlist
        depth: isView ? (view?.depth ?? 0) : treeRow !== undefined ? treeRow.depth : 0
        label: treeRow !== undefined ? treeRow.name : ""
        isFolder: isView ? view?.folder === true : treeRow !== undefined && treeRow.folder
        expanded: isFolder && (isView ? root.isViewOpen(modelData) : root.isFolderOpen(treeRow))
        // An Engine folder that holds tracks is a playlist too: its row
        // picks it, and only the chevron opens and closes.
        chevronClickable: isFolder && !folderOnly && !isView && !root.filtering
        onChevronClicked: root.toggleFolder(treeRow)
        quietCurrent: isFolder && !isCurrent && !expanded
            && (isView ? root.shownViewParts.some(key => root.viewIsIn(key, modelData)) : root.shownFolders.has(modelData))
        showsCount: !folderOnly
        // A fixed row's kind ("all", "recordings"), "" for a playlist: by
        // its place, as a stick playlist may have a fixed row's name.
        readonly property string fixedKind: root.fixedKindAt(index)
        readonly property bool isFixed: fixedKind.length > 0
        readonly property bool isAll: fixedKind === "all"
        readonly property bool isRecordings: fixedKind === "recordings"
        // The stick playlist the row is: its own name, or the playlist a
        // fixed row stands for ("" for none, "All tracks" among them).
        readonly property string playlist: isFixed ? root.fixedPlaylistAt(index)
            : (folderOnly || isView ? "" : modelData)
        readonly property bool hasPlaylist: playlist.length > 0
        // Staged to be created: not on the stick yet, so no count, no
        // summary, nothing to delete or rename; its menu takes it back.
        readonly property bool isNew: !isFixed && !isView && root.canCreate && root.newPlaylists.indexOf(modelData) >= 0
            && !root.listedAsTheSticks(modelData)
        pendingNew: isNew || (treeRow !== undefined && treeRow.staged === true)
        pendingMove: treeRow !== undefined && treeRow.moved === true
        // Rows of the stick's tree move, and while no filter narrows it
        // (the rows shown are then not the tree).
        dragEnabled: root.canMoveTree && treeRow !== undefined && !isFixed && !isNew
        moveDropTarget: root.dropPlan !== null && root.dropPlan.intoPath === modelData
        // Down a row while the gap of a dragged row is open above it.
        readonly property real contentTop: y
        transform: Translate {
            y: root.gapShiftFor(contentTop)
            Behavior on y { NumberAnimation { duration: Theme.shortTransitionDuration } }
        }
        onHeldChanged: root.rowHeld = held
        // A row made anew under the pointer (a scan refresh) is destroyed
        // while held: the list must not stay held for the next press.
        onRowDragStarted: root.beginRowDrag(treeRow)
        onRowDragMoved: scenePosition => root.moveRowDrag(scenePosition)
        onRowDragFinished: root.endRowDrag()
        // "All tracks" counts what it lists: the rows a save wrote too,
        // until the stick has been read again.
        // Own Recordings counts its rows too: the playlist's tracks and
        // every recording.
        count: isAll ? root.scanController.totalTrackCount + (root.scanController.importAwaitingReadCount ?? 0)
            : isRecordings ? (root.scanController.recordingCount ?? 0)
                + (hasPlaylist ? (root.scanController.playlistTrackCounts[playlist] ?? 0) : 0)
            : isView ? (view?.count ?? 0)
            : isNew || folderOnly ? 0 : (root.scanController.playlistTrackCounts[modelData] ?? 0)
        // By the row shown, not ListView.isCurrentItem: a scan rebuilds
        // the model, and the view then puts its current index back at the
        // first row while the page keeps showing the playlist it opened on.
        isCurrent: isFixed ? root.shownFixedRow === fixedKind
            : isView ? root.shownViewParts.indexOf(modelData) >= 0
            : folderOnly ? modelData === root.shownFolder
            : root.shownFixedRow.length === 0 && modelData === root.shownPlaylist
        onDropTargetChanged: root.noteDropTarget(playlist, dropTarget)
        // A fixed row that is a playlist shows its delete as that
        // playlist's row would, and takes nothing while it waits.
        pendingDelete: folderOnly ? treeRow.staged !== true && root.pendingRevision >= 0
                && root.isFolderPendingDelete(modelData)
            : (!isFixed || (!isAll && hasPlaylist)) && !isNew && !isView && root.pendingRevision >= 0
                && root.isPendingDelete(playlist)
        // "All tracks" changes by the tracks an import brings, a fixed
        // row's playlist as that playlist.
        edited: !isFixed ? !isNew && !folderOnly && !isView && root.pendingRevision >= 0 && root.isEdited(modelData)
            : isAll ? countChange !== 0 : hasPlaylist && root.pendingRevision >= 0 && root.isEdited(playlist)
        pendingRename: !isFixed && !isNew && !folderOnly && !isView && root.pendingRevision >= 0 && root.isRenamed(modelData)
        countChange: root.pendingRevision >= 0 && !folderOnly && !isView && (!isRecordings || hasPlaylist)
            ? root.trackCountChange(isAll ? "" : playlist) : 0
        showsThumbnail: true
        iconName: isRecordings ? "media-record" : folderOnly || (isView && isFolder) ? (expanded ? "folder-open" : "folder") : ""
        checkable: root.checkable && !folderOnly && !isView
        checkState: root.checkable && root.checkRevision >= 0 ? root.checkStateOf(isAll ? "" : modelData) : Qt.Unchecked
        checkEnabled: root.checkable && root.checksEnabled && root.checkRevision >= 0 && root.checkEnabledFor(isAll ? "" : modelData)
        // What the box shows, in words, and what a click does next: the
        // half-filled box of a playlist with some of its tracks ticked was
        // not clear by itself.
        checkTooltip: {
            const what = isAll ? "tracks" : "tracks of this playlist";
            if (checkState === Qt.Checked) {
                return "All " + what + " are ticked. Click to untick them all.";
            }
            if (checkState === Qt.PartiallyChecked) {
                return "Some " + what + " are ticked. Click to tick them all.";
            }
            return "No " + what + " are ticked. Click to tick them all.";
        }
        onCheckToggled: checked => root.playlistCheckToggled(isAll ? "" : modelData, checked)
        thumbnailSource: isView ? (view?.thumbnail ?? "") : isNew || isRecordings ? "" : ((root.scanController.playlistThumbnails || {})[isAll ? "" : modelData] ?? "")
        // The summary's part: the pointer on a row that has one, a
        // press or the wheel there, and what to show for it. Own
        // Recordings sums up its playlist's tracks, once the stick has
        // that playlist; the recordings no library lists are left out.
        readonly property bool hasSummary: !isNew && !isView && (folderOnly ? typeof root.scanController.folderSummary === "function" : true)
            && (!isRecordings
            || (hasPlaylist && root.scanController.playlistNames.indexOf(playlist) >= 0))
        // A playlist or a folder has a summary page; "All tracks", Own
        // Recordings, a playlist still to be made and a view have not.
        readonly property bool offersPage: !isFixed && !isNew && !isView
        function summaryFor() {
            if (folderOnly) {
                return root.scanController.folderSummary(root.playlistsUnder(treeRow));
            }
            return root.scanController.playlistSummary(isAll ? "" : playlist);
        }
        onRowHoveredChanged: {
            if (rowHovered) {
                root.noteSummaryPointer(hoverAt);
            }
            root.noteSummaryHover(this, rowHovered && hasSummary);
        }
        onHoverAtChanged: {
            if (rowHovered) {
                root.noteSummaryPointer(hoverAt);
            }
        }
        onSummaryDismissed: root.dismissSummary(this)
        Component.onDestruction: {
            if (held) {
                root.rowHeld = false;
            }
            root.noteSummaryHover(this, false);
            root.noteFileRow(this, false);
        }
        // The index the page gets is the playlist's place among the
        // stick's (plus one for "All tracks"), whatever rows the list has
        // before it or has filtered out.
        keyboardHere: rowKeys.activeFocus && index === root.keyboardRow
        // The view hands the focus to its current row whenever that changes
        // or the rows are replaced, as when a folder opens.
        onActiveFocusChanged: {
            if (activeFocus && rowKeys.activeFocusOnTab) {
                rowKeys.forceActiveFocus(Qt.OtherFocusReason);
            }
        }
        onPicked: isView ? root.pickView(modelData, (pickModifiers & Qt.ControlModifier) !== 0)
            : isNew ? root.newPlaylistPicked(modelData)
            : isFixed && !isAll ? root.fixedRowPicked(fixedKind)
            : folderOnly ? root.pickFolder(treeRow)
            : root.playlistPicked(isAll ? 0 : root.scanController.playlistNames.indexOf(modelData) + 1, modelData)
        acceptsTrackDrop: root.trackDropsEnabled && hasPlaylist && !pendingDelete
            && (playlist !== root.shownPlaylist || root.droppedTrackPlaylists.indexOf(playlist) < 0)
        heldDropTarget: hasPlaylist && root.heldDropTarget.length > 0 && root.heldDropTarget === playlist
        onTrackDropped: root.trackDropped(playlist)
        // Files go into a playlist, or into none ("All tracks"); a fixed
        // row that is no playlist takes none.
        acceptsFileDrop: root.fileDropsEnabled && !pendingDelete && (isAll || hasPlaylist)
        onFilesDropped: urls => {
            root.noteFilesLetGo();
            root.filesDropped(isAll ? "" : playlist, urls, treeIndex);
        }
        onFileDropTargetChanged: root.noteFileRow(this, fileDropTarget)
        onContextRequested: {
            // Nothing of a view is renamed, deleted or taken back.
            if (isView) {
                root.viewContextRequested(modelData, this);
                return;
            }
            if (folderOnly) {
                if (treeRow) {
                    root.folderContextRequested(modelData, label, root.playlistsUnder(treeRow), this);
                }
                return;
            }
            if (!isFixed) {
                root.playlistContextRequested(modelData, this);
            } else if (isAll || hasPlaylist) {
                root.fixedRowContextRequested(fixedKind, this);
            }
        }
    }

    footer: Column {
        width: root.width
        visible: root.canCreate
        height: visible ? implicitHeight : 0
        readonly property real contentTop: y
        transform: Translate {
            y: root.gapShiftFor(contentTop)
            Behavior on y { NumberAnimation { duration: Theme.shortTransitionDuration } }
        }
        ItemDelegate {
            objectName: "createPlaylistRow"
            width: root.width
            height: 32
            leftPadding: 8
            onClicked: root.createRequested()
            // A dragged track takes this row too: it makes a new
            // playlist with the track in it. Its own area, on top of the
            // list's, so a drop here never falls through to the empty
            // part of the list.
            DropArea {
                objectName: "createPlaylistTrackDropArea"
                anchors.fill: parent
                enabled: root.canCreate && root.trackDropsEnabled
                keys: ["seabass/track"]
                onEntered: drag => {
                    // The page's own card contract only.
                    if (!drag.source || drag.source.sourceId === undefined) {
                        drag.accepted = false;
                    } else {
                        root.createRowHoldsTrack = true;
                    }
                }
                onExited: root.createRowHoldsTrack = false
                onDropped: drop => {
                    root.createRowHoldsTrack = false;
                    drop.accept(Qt.CopyAction);
                    root.trackDroppedForNew();
                }
            }
            // Files held over the empty part of the list, and tracks
            // held over this row or it, go into a new playlist: an
            // outline over the row says so. Over it, not in place of its
            // background, which shows the row hovered, pressed and in
            // focus.
            Rectangle {
                objectName: "createPlaylistDropOutline"
                anchors.fill: parent
                visible: newPlaylistFileDropArea.containsDrag || root.createRowHoldsTrack
                color: "transparent"
                border.color: Theme.accent
                border.width: 2
                radius: Theme.cornerRadius
            }
            contentItem: Row {
                spacing: Theme.tightSpacing
                SeabassIcon {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "list-add"
                    size: Theme.iconSizeSmall * 0.75
                    color: Theme.textMuted
                }
                Label {
                    textFormat: Text.PlainText
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("New Playlist...")
                    color: Theme.textMuted
                }
            }
        }
        ItemDelegate {
            objectName: "newFolderRow"
            width: root.width
            height: 32
            leftPadding: 8
            onClicked: root.newFolderRequested()
            // A dragged row held over it wears the same outline a folder
            // row wears for a drop into it.
            Rectangle {
                objectName: "newFolderDropOutline"
                anchors.fill: parent
                visible: root.dropPlan !== null && root.dropPlan.intoNewFolder === true
                color: "transparent"
                border.color: Theme.accent
                border.width: 2
                radius: Theme.cornerRadius
            }
            contentItem: Row {
                spacing: Theme.tightSpacing
                SeabassIcon {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "folder-new"
                    size: Theme.iconSizeSmall * 0.75
                    color: Theme.textMuted
                }
                Label {
                    textFormat: Text.PlainText
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("New Folder...")
                    color: Theme.textMuted
                }
            }
        }
    }
}
