// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import SeabassGui

// A playlist opened as a window of its own (Browse, "Open playlist as
// popup"): a resizable tool window that stays above Browse and lists the
// playlist's tracks, read only. A track dragged out of it is dragged by
// Browse's own drag card (TrackDragItem): this window reports where the
// pointer is, in screen coordinates, and the page shows the card there
// and delivers the drop, so a drag from here behaves as one from a
// Browse row, onto the playlists on the left or into the playlist shown.
// No system drag: its drop targets would have to be rewritten to follow
// a mime type, and the card's hints, gaps and spring-loading with them.
Window {
    id: root
    objectName: "playlistPopupWindow"

    // The playlist, as the sidebar names it.
    property string playlist: ""
    // The page's ScanController, which feeds the rows.
    property var controller: null
    // The ScanPage, which shows the drag card (popupDragStart,
    // popupDragMove, popupDragEnd).
    property var host: null
    property string keyNotation: "camelot"
    // The tracks, in the playlist's order; read again when the stick's
    // playlists change.
    property var tracks: root.controller ? root.controller.playlistTracks(root.playlist) : []
    readonly property int trackCount: root.tracks.length

    title: root.playlist
    width: Theme.scaled(560)
    height: Theme.scaled(520)
    minimumWidth: Theme.scaled(360)
    minimumHeight: Theme.scaled(200)
    flags: Qt.Tool | Qt.WindowStaysOnTopHint | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
        | Qt.WindowSystemMenuHint
    color: Theme.background
    visible: true

    Connections {
        target: root.controller
        function onPlaylistNamesChanged() {
            root.tracks = root.controller.playlistTracks(root.playlist);
        }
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

    ListView {
        id: list
        objectName: "playlistPopupList"
        anchors.fill: parent
        clip: true
        model: root.tracks
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        Label {
            anchors.centerIn: parent
            visible: list.count === 0
            text: qsTr("No tracks in this playlist")
            color: Theme.textMuted
        }

        delegate: Rectangle {
            id: row
            required property int index
            required property var modelData
            objectName: "playlistPopupRow"
            width: ListView.view.width
            height: Theme.iconSizeNormal + 2 * Theme.tightSpacing
            color: area.pressed ? Theme.rowPressed : area.containsMouse ? Theme.rowHover
                : index % 2 === 0 ? Theme.rowEven : Theme.rowOdd

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.tightSpacing
                anchors.rightMargin: Theme.tightSpacing
                spacing: Theme.rowSpacing
                Rectangle {
                    Layout.preferredWidth: Theme.iconSizeNormal
                    Layout.preferredHeight: Theme.iconSizeNormal
                    color: Theme.surface
                    radius: Theme.coverRadius(Math.min(width, height))
                    ArtworkImage {
                        anchors.fill: parent
                        source: row.modelData.artworkPath
                        fallbackSource: row.modelData.fallbackArtworkPath
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 1
                    Label {
                        objectName: "playlistPopupTitle"
                        text: row.modelData.title
                        font.bold: true
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Label {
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
                    text: row.modelData.bpm > 0 ? root.formatBpm(row.modelData.bpm) : ""
                }
                Label {
                    text: root.formatDuration(row.modelData.durationSeconds)
                }
            }

            MouseArea {
                id: area
                objectName: "playlistPopupRowArea"
                anchors.fill: parent
                hoverEnabled: true
                preventStealing: true
                property point pressedAt: Qt.point(0, 0)
                property bool dragging: false
                cursorShape: area.dragging ? Qt.ClosedHandCursor : Qt.ArrowCursor
                function global(mouse) {
                    const p = area.mapToGlobal(mouse.x, mouse.y);
                    return p;
                }
                onPressed: mouse => {
                    area.pressedAt = Qt.point(mouse.x, mouse.y);
                    area.dragging = false;
                }
                onPositionChanged: mouse => {
                    if (!area.pressed || !root.host) {
                        return;
                    }
                    const at = area.global(mouse);
                    if (area.dragging) {
                        root.host.popupDragMove(at.x, at.y);
                        return;
                    }
                    const moved = Math.hypot(mouse.x - area.pressedAt.x, mouse.y - area.pressedAt.y);
                    if (moved >= Qt.styleHints.startDragDistance) {
                        area.dragging = root.host.popupDragStart(row.modelData, root.playlist, at.x, at.y);
                    }
                }
                onReleased: mouse => {
                    if (area.dragging) {
                        const at = area.global(mouse);
                        area.dragging = false;
                        root.host.popupDragEnd(at.x, at.y);
                    }
                }
                onCanceled: {
                    if (area.dragging) {
                        area.dragging = false;
                        root.host.popupDragCancel();
                    }
                }
            }
        }
    }
}
