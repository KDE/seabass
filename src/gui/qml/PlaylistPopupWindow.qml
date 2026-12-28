// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import SeabassGui

// A playlist opened as a window of its own (Browse, "Open playlist as
// popup"): a resizable tool window over Browse that lists the playlist's
// tracks as Browse would show them, staged edits included, read only.
// A track dragged out of it is a system drag of mime type seabass/track,
// whose text is JSON: {token, playlist, track} (track: the drag
// contract's fields, see TrackDragItem). The window system carries it,
// so no window needs to know where the other is on screen (Wayland tells
// no client). Browse's popupDropArea takes it when the token is its own
// and drives its drag card with it: hints, gaps, spring-loading and the
// Add/Move question work as for a drag from a Browse row. Nothing else
// takes it: no file URLs go with it.
Window {
    id: root
    objectName: "playlistPopupWindow"

    // path-ok: #324, the playlist as the sidebar names it; the sidebar
    // knows no playlist ids.
    property string playlist: ""
    // A folder's window (Browse, a folder's "Open playlist as popup"):
    // `playlist` is then the page's key for it, `folderName` its name and
    // `folderPlaylists` the playlists under it, in the players' order. It
    // lists nothing until "Show All Tracks Under This Folder" is pressed,
    // and is read only: its tracks can only be dragged out.
    property bool folder: false
    property string folderName: ""
    property var folderPlaylists: []
    property bool folderTracksLoaded: false
    // The page's ScanController, which feeds the rows.
    property var controller: null
    // The page's PlaylistEditController: staged removals are marked, and
    // the rows are read again when what is staged changes.
    property var editController: null
    // The ScanPage, which owns the drag card (trackDragCard.canDrag).
    property var host: null
    // The player the covers' keys play through (the page's own).
    property var playbackController: null
    // Put in every drag's payload: the page takes only its own.
    property string dragToken: ""
    // The staged renames that involved this name when the window opened
    // (ScanPage.renamesInvolving): the page closes the window when they
    // change.
    property string renamesWhenOpened: ""
    property string keyNotation: "camelot"
    // The app's AppSettingsController: the rows' zoom (trackRowSize) is its
    // setting, the one Browse uses too.
    property var appSettings: null
    // The zoom stops, as Browse has them (RowSizes): Extra large only with
    // the experimental features on. The pop-up's rows carry no rating,
    // album, comment or cues, so Large and Extra large are taller rows with
    // a larger cover, not the third line and the cue lane.
    readonly property int lastRowSizeStop: root.appSettings && root.appSettings.experimentalFeaturesEnabled === true ? 4 : 3
    readonly property int rowSizeStop: root.appSettings
        ? Math.max(0, Math.min(root.lastRowSizeStop, root.appSettings.trackRowSize)) : 2
    property real rowHeight: RowSizes.heights[root.rowSizeStop]
    property real coverSize: RowSizes.coverSizes[root.rowSizeStop]
    Behavior on rowHeight { NumberAnimation { id: rowHeightAnimation; duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic } }
    Behavior on coverSize { NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic } }
    // The row point at the anchor stays where it is while the size changes
    // (as in Browse): its index, how far into it the view was, and where in
    // the view it sits (0: the first visible row, or the pointer's y).
    property int zoomAnchorIndex: -1
    property real zoomAnchorFraction: 0
    property real zoomAnchorOffset: 0
    function anchorAt(viewY) {
        const h = root.rowHeight;
        if (h > 0 && list.count > 0) {
            const offset = viewY === undefined ? 0 : Math.max(0, Math.min(list.height, viewY));
            root.zoomAnchorOffset = offset;
            const at = Math.max(0, list.contentY - list.originY + offset) / h;
            root.zoomAnchorIndex = Math.min(list.count - 1, Math.floor(at));
            root.zoomAnchorFraction = at - Math.floor(at);
        }
    }
    function setRowSizeStop(stop, viewY) {
        if (root.appSettings) {
            const next = Math.max(0, Math.min(root.lastRowSizeStop, stop));
            if (next !== root.rowSizeStop && root.zoomAnchorIndex < 0) {
                root.anchorAt(viewY);
            }
            root.appSettings.trackRowSize = next;
        }
    }
    function clampListY(y) {
        const top = list.originY;
        const bottom = top + Math.max(0, list.contentHeight + list.bottomMargin - list.height);
        return Math.max(top, Math.min(bottom, y));
    }
    function applyZoomAnchor() {
        if (root.zoomAnchorIndex >= 0) {
            list.forceLayout();
            list.contentY = root.clampListY(list.originY
                + (root.zoomAnchorIndex + root.zoomAnchorFraction) * root.rowHeight - root.zoomAnchorOffset);
        }
    }
    onRowHeightChanged: root.applyZoomAnchor()
    Connections {
        target: rowHeightAnimation
        function onRunningChanged() {
            // Not while a newer notch has the size on its way elsewhere.
            if (!rowHeightAnimation.running && root.rowHeight === RowSizes.heights[root.rowSizeStop]) {
                root.applyZoomAnchor();
                list.contentY = root.clampListY(list.contentY);
                root.zoomAnchorIndex = -1;
            }
        }
    }
    // A track is dragged out of here right now (the window system's drag
    // runs until it is let go).
    property bool dragRunning: false
    // Set false by the tests: everything up to the window system's drag,
    // not the drag itself (it would wait for a real pointer).
    property bool systemDrag: true
    // The payload of the drag started last.
    property string lastDragPayload: ""
    signal dragStarted(string payload)

    // The tracks, in the playlist's order with the staged state.
    property var tracks: root.read()
    readonly property int trackCount: root.tracks.length

    title: root.folder ? root.folderName : root.playlist
    width: Theme.scaled(560)
    height: Theme.scaled(520)
    minimumWidth: Theme.scaled(360)
    minimumHeight: Theme.scaled(200)
    // Over Browse through transientParent (set by the page), not through
    // a stays-on-top hint: Wayland ignores that, and elsewhere it would
    // keep the window over every other program too.
    flags: Qt.Tool | Qt.WindowTitleHint | Qt.WindowCloseButtonHint | Qt.WindowSystemMenuHint
    color: Theme.background
    visible: true

    function read() {
        if (root.folder) {
            return root.controller && root.folderTracksLoaded ? root.controller.folderTracks(root.folderPlaylists) : [];
        }
        return root.controller ? root.controller.playlistTracks(root.playlist) : [];
    }
    function loadFolderTracks() {
        root.folderTracksLoaded = true;
        root.reread();
    }
    function reread() {
        root.tracks = root.read();
    }
    Connections {
        target: root.controller
        // The stick read again, or a track count changed.
        function onPlaylistNamesChanged() {
            Qt.callLater(root.reread);
        }
    }
    Connections {
        target: root.editController
        ignoreUnknownSignals: true
        function onPendingChanged() {
            Qt.callLater(root.reread);
        }
        function onPendingRevisionChanged() {
            Qt.callLater(root.reread);
        }
    }

    // Closed by the page (stick changed, playlist staged for deletion or
    // renamed): gone now, or once a drag out of it is over.
    property bool disposeWhenIdle: false
    function dispose() {
        root.hide();
        if (root.dragRunning) {
            root.disposeWhenIdle = true;
            return;
        }
        root.destroy(100);
    }

    function dragPayload(track) {
        return JSON.stringify({
            token: root.dragToken,
            playlist: root.playlist,
            track: {
                sourceId: track.sourceId, filePath: track.filePath, title: track.title, artist: track.artist,
                durationSeconds: track.durationSeconds, bpm: track.bpm, key: track.key,
                artworkPath: track.artworkPath, fallbackArtworkPath: track.fallbackArtworkPath,
                streamingSource: track.streamingSource, playlistNames: track.playlistNames
            }
        });
    }

    function removalStaged(filePath) {
        const edits = root.editController;
        return edits !== null && edits.pendingRevision >= 0
            && (("leavesPlaylist" in edits) ? edits.leavesPlaylist(root.playlist, filePath)
                                            : edits.isRemovalStaged(root.playlist, filePath)) === true;
    }

    function formatBpm(value) {
        const oneDecimal = value.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }
    function formatDuration(seconds) {
        const total = Math.round(seconds);
        const s = total % 60;
        return Math.floor(total / 60) + ":" + (s < 10 ? "0" : "") + s;
    }

    // The zoom, in a thin bar above the list.
    Rectangle {
        id: zoomBar
        objectName: "playlistPopupZoomBar"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: zoomSlider.implicitHeight + 2 * Theme.tightSpacing
        color: Theme.surface
        RowSizeSlider {
            id: zoomSlider
            anchors.right: parent.right
            anchors.rightMargin: Theme.tightSpacing
            anchors.verticalCenter: parent.verticalCenter
            stop: root.rowSizeStop
            lastStop: root.lastRowSizeStop
            onStopWanted: wanted => root.setRowSizeStop(wanted)
        }
    }

    ListView {
        id: list
        objectName: "playlistPopupList"
        anchors.top: zoomBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: root.tracks
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        // Ctrl + wheel over the list zooms, as in Browse; a plain wheel
        // still scrolls.
        WheelHandler {
            id: ctrlWheelZoom
            objectName: "popupCtrlWheelZoom"
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            acceptedModifiers: Qt.ControlModifier
            property real remainder: 0
            onWheel: event => {
                if (event.phase === Qt.ScrollMomentum) {
                    event.accepted = false;
                    return;
                }
                const notches = RowSizes.wheelNotches(ctrlWheelZoom, ctrlWheelIdle, event);
                if (notches !== 0) {
                    // event.y is in the list's contentItem, not in the view.
                    root.setRowSizeStop(root.rowSizeStop + notches,
                                        ctrlWheelZoom.parent.mapToItem(list, event.x, event.y).y);
                }
                event.accepted = true;
            }
        }
        Timer {
            id: ctrlWheelIdle
            interval: 400
            onTriggered: ctrlWheelZoom.remainder = 0
        }

        Label {
            textFormat: Text.PlainText
            anchors.centerIn: parent
            visible: list.count === 0 && (!root.folder || root.folderTracksLoaded)
            text: root.folder ? qsTr("No tracks under this folder") : qsTr("No tracks in this playlist")
            color: Theme.textMuted
        }
        EmptyState {
            objectName: "playlistPopupFolderEmptyState"
            visible: root.folder && !root.folderTracksLoaded
            iconName: "folder"
            text: qsTr("The tracks under this folder are not listed yet.")
            actionText: qsTr("Show All Tracks Under This Folder")
            onActionTriggered: root.loadFolderTracks()
        }

        delegate: Rectangle {
            id: row
            required property int index
            required property var modelData
            readonly property bool staged: row.modelData.pendingAddition === true || row.modelData.pendingMove === true
            readonly property bool removalStaged: root.removalStaged(row.modelData.filePath)
            objectName: "playlistPopupRow"
            width: ListView.view.width
            height: root.rowHeight
            color: area.pressed ? Theme.rowPressed : area.containsMouse ? Theme.rowHover
                : index % 2 === 0 ? Theme.rowEven : Theme.rowOdd

            RowLayout {
                id: rowCells
                anchors.fill: parent
                anchors.topMargin: -RowSizes.overhang(rowCells.implicitHeight, row.height)
                anchors.bottomMargin: anchors.topMargin
                anchors.leftMargin: Theme.tightSpacing
                anchors.rightMargin: Theme.tightSpacing
                spacing: Theme.rowSpacing
                // The cover plays the track as a Browse row's does. The row's
                // MouseArea (the drag) lies over it and takes the press, so
                // its click is passed on to the cover's key below.
                PlayableCover {
                    id: cover
                    objectName: "playlistPopupCover"
                    Layout.preferredWidth: root.coverSize
                    Layout.preferredHeight: root.coverSize
                    source: row.modelData.artworkPath
                    fallbackSource: row.modelData.fallbackArtworkPath
                    playbackController: root.playbackController
                    playSource: root.host ? ({format: root.host.format, libraryPath: root.host.currentPath(),
                                              sourceId: row.modelData.sourceId}) : ({})
                    // The library's own row for the track (it has the cues);
                    // none when Browse's library does not hold the track.
                    readonly property var libraryRow: root.host ? root.host.libraryRow(row.modelData.sourceId) : null
                    playFilePath: libraryRow !== null && (row.modelData.streamingSource || "").length === 0
                        ? row.modelData.filePath || "" : ""
                    trackFilePath: row.modelData.filePath || ""
                    unavailableText: libraryRow === null
                        ? qsTr("This track is not in the library Browse has open")
                        : qsTr("No audio file for this track on the stick")
                    rowHovered: area.containsMouse
                    onPlayRequested: root.host.playPopupTrack(row.modelData, root.tracks)
                }
                // Compact: title and artist on one line; otherwise two.
                GridLayout {
                    Layout.fillWidth: true
                    columns: root.rowSizeStop === 0 ? 2 : 1
                    columnSpacing: 8
                    rowSpacing: 1
                    Label {
                        textFormat: Text.PlainText
                        objectName: "playlistPopupTitle"
                        text: row.modelData.title
                        font.bold: root.rowSizeStop !== 0
                        // As Browse shows it: staged in or moved, italic
                        // and muted; staged out, struck through.
                        font.italic: row.staged
                        font.strikeout: row.removalStaged
                        color: row.staged ? Theme.textMuted : Theme.text
                        elide: Text.ElideRight
                        Layout.fillWidth: root.rowSizeStop !== 0
                        Layout.maximumWidth: root.rowSizeStop === 0 ? Math.round(row.width * 0.5) : -1
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "playlistPopupArtist"
                        text: row.modelData.artist
                        color: Theme.textMuted
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }
                KeyBadge {
                    keyName: row.modelData.key
                    notation: root.keyNotation
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "playlistPopupBpm"
                    text: row.modelData.bpm > 0 ? root.formatBpm(row.modelData.bpm) : "-"
                }
                Label {
                    textFormat: Text.PlainText
                    text: root.formatDuration(row.modelData.durationSeconds)
                }
            }

            // What the window system drags: the row's picture, the track
            // as seabass/track text, nothing else.
            Item {
                id: dragSource
                objectName: "playlistPopupDragSource"
                anchors.fill: parent
                property var grab: null
                Drag.dragType: Drag.Automatic
                Drag.supportedActions: Qt.CopyAction | Qt.MoveAction
                Drag.proposedAction: Qt.CopyAction
                Drag.mimeData: ({"seabass/track": root.dragPayload(row.modelData)})
                Drag.onDragFinished: dropAction => {
                    root.dragRunning = false;
                    dragSource.grab = null;
                    // The window system had the button; let the row go.
                    if (area.pressed) {
                        area.enabled = false;
                        area.enabled = true;
                    }
                    if (root.disposeWhenIdle) {
                        root.destroy(100);
                    }
                }
            }

            MouseArea {
                id: area
                objectName: "playlistPopupRowArea"
                anchors.fill: parent
                hoverEnabled: true
                property point pressedAt: Qt.point(0, 0)
                // Set once the pointer has moved a drag's distance, whether
                // or not a drag could start, and cleared only by the next
                // press: the click that follows the release is a drag's end.
                property bool started: false
                onPressed: mouse => {
                    area.pressedAt = Qt.point(mouse.x, mouse.y);
                    area.started = false;
                    if (root.systemDrag) {
                        row.grabToImage(result => {
                            dragSource.grab = result;
                            dragSource.Drag.imageSource = result.url;
                        });
                    }
                }
                onPositionChanged: mouse => {
                    if (!area.pressed || area.started || root.dragRunning) {
                        return;
                    }
                    const moved = Math.hypot(mouse.x - area.pressedAt.x, mouse.y - area.pressedAt.y);
                    if (moved < Qt.styleHints.startDragDistance) {
                        return;
                    }
                    area.started = true;
                    if (!root.host || !root.host.trackDragCard.canDrag(row.modelData)) {
                        return;
                    }
                    root.lastDragPayload = root.dragPayload(row.modelData);
                    root.dragStarted(root.lastDragPayload);
                    if (root.systemDrag) {
                        dragSource.Drag.hotSpot = area.pressedAt;
                        root.dragRunning = true;
                        dragSource.Drag.active = true;
                    }
                }
                onClicked: mouse => {
                    // A press on the cover is the key's, unless it was a drag.
                    if (!area.started && cover.playKey.visible && cover.playKey.enabled
                        && cover.contains(area.mapToItem(cover, mouse.x, mouse.y))) {
                        cover.press();
                    }
                }
            }
        }
    }
}
