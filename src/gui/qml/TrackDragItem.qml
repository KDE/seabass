// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A track being dragged out of Browse or the Matching panel (playlist
// editing): a card with the track's cover, title, artist,
// key, BPM and length in Browse's row styling, under the pointer. One per
// page, placed over the page's content: a row's own delegate is clipped
// by its list and can be recycled while the pointer is far away, so the
// card is never part of it. TrackDragArea starts it from a row.
//
// Dropped on a playlist, it does nothing yet. It stays where it landed and
// asks: "Add to <playlist>", and "Move to <playlist>" when Browse shows a
// playlist the track is in. Dropped on a playlist the track is already
// in, it says so and offers to move it to the end, Cancel the default: a
// playlist holds a track once (Engine allows no second entry), so a
// second Add would only have moved it. Only a button stages anything,
// unless Shift (add) or Ctrl (move) is held at the drop, which chooses at
// once, as the buttons' tooltips say; and Save writes it, as for every
// other playlist edit: the user knows what will happen before it does.
// Escape or a click anywhere else lets it go.
//
// The drag contract, which every drop target relies on (the playlist rows
// here, and reordering within a playlist): Drag.keys is
// ["seabass/track"], and the drag source is this item, carrying the
// properties below from sourceId to playlistNames.
Rectangle {
    id: card

    // ---- The dragged track (the contract) ----
    // The item the press that armed the card was on: a drop area can tell
    // a drag that began in itself.
    property var armedFrom: null
    property string sourceId: ""
    property string filePath: ""
    property string title: ""
    property string artist: ""
    property double durationSeconds: 0
    property double bpm: 0
    property string key: ""
    property string artworkPath: ""
    property string fallbackArtworkPath: ""
    property string streamingSource: ""
    property var playlistNames: []

    // ---- Several tracks (#564) ----
    // All that are dragged, the one above among them, each with filePath,
    // title and playlistNames; empty for one track. Set by takeAlong().
    property var tracks: []
    readonly property bool several: card.tracks.length > 1
    // Which of the selected tracks do not come along, and why, in a
    // sentence; "" when all do. Set by the page with takeAlong().
    property string leftOut: ""
    // Whether a file is staged to leave a playlist: a drop adds it again,
    // as "Add to" does. The page's to answer.
    property var leavesPlaylist: (playlist, filePath) => false
    // The dragged tracks `playlist` does not have: those a drop adds.
    function missingFrom(playlist) {
        return (card.several ? card.tracks : [card]).filter(track => (track.playlistNames ?? []).indexOf(playlist) < 0
            || (card.several && card.leavesPlaylist(playlist, track.filePath)));
    }
    // The playlists that have every one of them.
    function playlistsOfAll() {
        return card.several ? card.playlistNames.filter(name => card.missingFrom(name).length === 0) : card.playlistNames;
    }
    // Between arm() and start(): the row's track is one of these.
    function takeAlong(tracks) {
        card.tracks = tracks.filter(track => card.canDrag(track));
    }

    property string keyNotation: "camelot"

    // What letting go here would do, said on the card while it is dragged
    // ("Hold to move it here" over the track list); empty, nothing said.
    // And whether the card stands back: once a gap in the list is open,
    // the faded row in it is where the track goes, and the card is only
    // the pointer.
    property string hint: ""
    property bool dimmed: false

    // "idle" (not shown), "dragging", "confirming" (dropped, asking) or
    // "closing" (fading out).
    readonly property string phase: internal.phase
    readonly property bool dragging: internal.phase === "dragging"
    readonly property bool confirming: internal.phase === "confirming"
    // The card carries its own drag once it started (DragCarrier): the row
    // it came from may be destroyed while it goes on.
    readonly property bool carried: carrier.carrying
    // The playlist it was dropped on, while it asks.
    readonly property string targetPlaylist: internal.targetPlaylist
    // The playlist a Move takes the track out of; empty, and no Move
    // offered, unless Browse shows a playlist the track is in.
    readonly property string moveFrom: internal.moveFrom
    // Where in the target playlist the track lands, when it was let go at
    // a place in the list (from 0); -1, at the end, as for a playlist row.
    readonly property int targetIndex: internal.targetIndex
    // The playlist it was dropped on holds the track already; of several,
    // every one.
    readonly property int missingInTarget: card.missingFrom(internal.targetPlaylist).length
    readonly property bool alreadyInTarget: internal.targetPlaylist.length > 0 && card.missingInTarget === 0

    signal addChosen(string playlist)
    signal moveChosen(string playlist, string fromPlaylist)
    // Moved to the end of the playlist it is already in.
    signal moveToEndChosen(string playlist)
    // Chosen at the drop by Shift or Ctrl, with no asking: sent just
    // before addChosen or moveChosen, so the page can wait for what follows.
    signal chosenAtDrop(bool moved, string playlist)

    // A track with a file on this stick: a streaming track has none, and
    // nothing can be put into a playlist without one.
    function canDrag(track) {
        // A row of the import's that no library has read yet (a track
        // not on the stick until Save, or one the save wrote before the
        // stick is read again) goes nowhere, and neither does a recording
        // no library lists (Own Recordings).
        return track !== null && track !== undefined && (track.filePath || "").length > 0
            && (track.streamingSource || "").length === 0 && track.unreadable !== true && track.recording !== true;
    }

    // The track as one map, the contract's fields only: what the page's
    // draggedTrack holds. Of several, the playlists that have them all, and
    // the tracks.
    function asMap() {
        const one = {sourceId: card.sourceId, filePath: card.filePath, title: card.title, artist: card.artist,
                durationSeconds: card.durationSeconds, bpm: card.bpm, key: card.key,
                artworkPath: card.artworkPath, fallbackArtworkPath: card.fallbackArtworkPath,
                streamingSource: card.streamingSource, playlistNames: card.playlistsOfAll()};
        return card.several ? Object.assign(one, {tracks: card.tracks}) : one;
    }

    // A press on a row that may turn into a drag: take the row's track and
    // stand under the pointer, held by the cover, at `x`, `y` of `from`.
    // Not shown yet: most presses are clicks.
    function arm(track, from, x, y) {
        if (internal.phase === "dragging") {
            return;
        }
        fadeOut.stop();
        internal.phase = "idle";
        card.armedFrom = from;
        card.tracks = [];
        card.leftOut = "";
        card.sourceId = track.sourceId || "";
        card.filePath = track.filePath || "";
        card.title = track.title || "";
        card.artist = track.artist || "";
        card.durationSeconds = track.durationSeconds || 0;
        card.bpm = track.bpm || 0;
        card.key = track.key || "";
        card.artworkPath = track.artworkPath || "";
        card.fallbackArtworkPath = track.fallbackArtworkPath || "";
        card.streamingSource = track.streamingSource || "";
        card.playlistNames = track.playlistNames || [];
        internal.targetPlaylist = "";
        internal.moveFrom = "";
        internal.targetIndex = -1;
        const at = from.mapToItem(card.parent, x, y);
        card.x = at.x - card.Drag.hotSpot.x;
        card.y = at.y - card.Drag.hotSpot.y;
    }

    // The press became a drag: the card plops into existence.
    // `remote`: the drag is a system drag from the playlist popup, which
    // the page's drop area reports as it moves (follow); the card keeps
    // no grab of its own then.
    function start(remote) {
        internal.droppedOn = "";
        internal.phase = "dragging";
        card.opacity = 0;
        plopIn.restart();
        card.Drag.active = true;
        if (remote !== true) {
            carrier.carry();
        }
    }

    // The pointer of a drag begun in the popup is at `x`, `y` of `from`,
    // an item of this window: the card is under it.
    function follow(from, x, y) {
        if (!card.parent) {
            return;
        }
        const at = from.mapToItem(card.parent, x, y);
        card.x = at.x - card.Drag.hotSpot.x;
        card.y = at.y - card.Drag.hotSpot.y;
    }

    // A playlist row took the drop (its DropArea, through the page), or a
    // place in the playlist shown did: `moveFrom` as the moveFrom above,
    // `atIndex` as targetIndex.
    function dropOn(playlist, moveFrom, atIndex) {
        internal.droppedOn = playlist;
        internal.pendingMoveFrom = moveFrom || "";
        internal.pendingIndex = atIndex === undefined ? -1 : atIndex;
    }

    // The keyboard modifiers held now, for a release with no event of the
    // carrier's (release() below).
    function heldModifiers() {
        return carrier.heldModifiers();
    }

    // The button was let go with `modifiers` held (Qt.ShiftModifier and
    // friends). Over a playlist the card stays and asks, unless Shift (add)
    // or Ctrl (move) was held alone: then it chooses at once. Not for a
    // track already in the playlist, nor Ctrl with nothing to move out of;
    // those ask. Anywhere else it goes. True when a playlist took the
    // drop, asked or chosen.
    function release(modifiers) {
        if (internal.phase !== "dragging") {
            return false;
        }
        internal.droppedOn = "";
        carrier.putDown();
        card.Drag.drop();
        if (internal.droppedOn.length === 0) {
            card.close();
            return false;
        }
        internal.targetPlaylist = internal.droppedOn;
        internal.moveFrom = internal.pendingMoveFrom;
        internal.targetIndex = internal.pendingIndex;
        internal.phase = "confirming";
        // Shift held at the drop adds, Ctrl held moves, with no asking
        // (the buttons' tooltips say so); both, or neither, ask.
        const shift = (modifiers & Qt.ShiftModifier) !== 0;
        const ctrl = (modifiers & Qt.ControlModifier) !== 0;
        if (!card.alreadyInTarget && shift !== ctrl) {
            if (shift) {
                card.chosenAtDrop(false, internal.targetPlaylist);
                card.addChosen(internal.targetPlaylist);
                card.close();
                return true;
            }
            if (card.moveFrom.length > 0) {
                card.chosenAtDrop(true, internal.targetPlaylist);
                card.moveChosen(internal.targetPlaylist, card.moveFrom);
                card.close();
                return true;
            }
        }
        // Grown by its buttons, it may reach past the page's edge.
        Qt.callLater(card.keepInside);
        card.forceActiveFocus();
        return true;
    }

    // Lets it go: Escape, a click elsewhere, a choice made, a drag
    // abandoned. Fades out where it is.
    function close() {
        if (internal.phase === "idle" || internal.phase === "closing") {
            return;
        }
        carrier.putDown();
        card.Drag.active = false;
        internal.phase = "closing";
        plopIn.stop();
        fadeOut.restart();
    }

    function keepInside() {
        if (!card.parent) {
            return;
        }
        const margin = Theme.tightSpacing;
        card.x = Math.max(margin, Math.min(card.x, card.parent.width - card.width - margin));
        card.y = Math.max(margin, Math.min(card.y, card.parent.height - card.height - margin));
    }

    QtObject {
        id: internal
        property string phase: "idle"
        property string targetPlaylist: ""
        property string moveFrom: ""
        // Set by dropOn() while Drag.drop() is delivered.
        property string droppedOn: ""
        property string pendingMoveFrom: ""
        property int targetIndex: -1
        property int pendingIndex: -1
    }

    visible: internal.phase !== "idle"
    // Above the floating Save button (EditSessionHost's 900), below a
    // scan's scrim.
    z: 950

    width: content.implicitWidth + 2 * Theme.tightSpacing
    height: content.implicitHeight + 2 * Theme.tightSpacing
    color: Theme.rowEven
    radius: Theme.cornerRadius
    // The accent outline a current or playing row has: this is the one
    // being acted on.
    border.color: Theme.accent
    border.width: 2

    Drag.keys: ["seabass/track"]
    Drag.supportedActions: Qt.CopyAction | Qt.MoveAction
    Drag.proposedAction: Qt.CopyAction
    // The pointer holds the card by its cover.
    Drag.hotSpot.x: Theme.tightSpacing + Theme.iconSizeNormal / 2
    Drag.hotSpot.y: Theme.tightSpacing + Theme.iconSizeNormal / 2

    // Scaled about the pointer, so the card grows out from under it and
    // what the drop targets see (the hot spot) never moves.
    // Standing back, it also shrinks towards the pointer, off the faded
    // row it would otherwise cover.
    transform: [
        Scale {
            id: plopScale
            origin.x: card.Drag.hotSpot.x
            origin.y: card.Drag.hotSpot.y
            xScale: card.plop
            yScale: card.plop
        },
        Scale {
            origin.x: card.Drag.hotSpot.x
            origin.y: card.Drag.hotSpot.y
            xScale: card.standBack
            yScale: card.standBack
        }
    ]
    readonly property real standBackScale: 0.6
    property real standBack: card.dragging && card.dimmed ? card.standBackScale : 1
    Behavior on standBack {
        NumberAnimation { duration: Theme.shortTransitionDuration }
    }
    property real plop: 1

    ParallelAnimation {
        id: plopIn
        NumberAnimation {
            target: card
            property: "plop"
            from: 0.6
            to: 1
            duration: Theme.shortTransitionDuration
            easing.type: Easing.OutBack
        }
        NumberAnimation {
            target: card
            property: "opacity"
            from: 0
            to: 1
            duration: Theme.shortTransitionDuration
        }
    }
    SequentialAnimation {
        id: fadeOut
        ParallelAnimation {
            NumberAnimation {
                target: card
                property: "opacity"
                to: 0
                duration: Theme.shortTransitionDuration
            }
            NumberAnimation {
                target: card
                property: "plop"
                to: 0.9
                duration: Theme.shortTransitionDuration
            }
        }
        ScriptAction {
            script: {
                internal.phase = "idle";
                card.plop = 1;
                card.opacity = 1;
            }
        }
    }

    Keys.onEscapePressed: card.close()
    // Return takes the default; for a track already in the playlist that
    // is Cancel.
    Keys.onReturnPressed: {
        if (card.confirming && card.alreadyInTarget) {
            card.close();
        }
    }
    Keys.onEnterPressed: {
        if (card.confirming && card.alreadyInTarget) {
            card.close();
        }
    }

    // Follows the pointer from the row's MouseArea on, and lets go where
    // the button is let go.
    DragCarrier {
        id: carrier
        objectName: "dragCarrier"
        onMoved: (sceneX, sceneY) => {
            if (!card.parent) {
                return;
            }
            const at = card.parent.mapFromItem(null, sceneX, sceneY);
            card.x = at.x - card.Drag.hotSpot.x;
            card.y = at.y - card.Drag.hotSpot.y;
        }
        onReleased: (sceneX, sceneY, modifiers) => card.release(modifiers)
        onCanceled: {
            if (card.dragging) {
                card.close();
            }
        }
    }

    // Clicks on the card itself stay on it: the page lets the card go on a
    // click anywhere else.
    MouseArea {
        anchors.fill: parent
        enabled: card.confirming
        acceptedButtons: Qt.AllButtons
    }

    ColumnLayout {
        id: content
        x: Theme.tightSpacing
        y: Theme.tightSpacing
        spacing: Theme.tightSpacing
        opacity: card.dragging && card.dimmed ? 0.5 : 1
        Behavior on opacity {
            NumberAnimation { duration: Theme.shortTransitionDuration }
        }

        // Browse's row, column for column, at its widths.
        RowLayout {
            spacing: Theme.rowSpacing
            Rectangle {
                Layout.preferredWidth: Theme.iconSizeNormal
                Layout.preferredHeight: Theme.iconSizeNormal
                color: Theme.surface
                radius: Theme.coverRadius(Math.min(width, height))
                ArtworkImage {
                    objectName: "dragArtwork"
                    anchors.fill: parent
                    source: card.artworkPath
                    fallbackSource: card.fallbackArtworkPath
                }
            }
            ColumnLayout {
                spacing: 1
                Layout.preferredWidth: Theme.scaled(200)
                Label {
                    textFormat: Text.PlainText
                    objectName: "dragTitle"
                    text: card.title
                    font.bold: true
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "dragArtist"
                    text: card.artist
                    color: Theme.textMuted
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
            }
            Label {
                textFormat: Text.PlainText
                objectName: "dragCount"
                visible: card.several
                text: qsTr("%1 tracks").arg(card.tracks.length)
                font.bold: true
                color: Theme.accent
            }
            KeyBadge {
                visible: !card.several
                keyName: card.key
                notation: card.keyNotation
            }
            Label {
                textFormat: Text.PlainText
                objectName: "dragBpm"
                visible: !card.several
                text: card.bpm > 0 ? card.formatBpm(card.bpm) : "-"
            }
            Label {
                textFormat: Text.PlainText
                objectName: "dragDuration"
                visible: !card.several
                text: card.formatDuration(card.durationSeconds)
            }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "dragHint"
            visible: card.dragging && card.hint.length > 0
            text: card.hint
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            Layout.alignment: Qt.AlignRight
        }

        Label {
            textFormat: Text.PlainText
            objectName: "dropAlreadyInLabel"
            visible: card.confirming && (card.alreadyInTarget
                                         || (card.several && card.missingInTarget < card.tracks.length))
            text: !card.several ? qsTr("Already in \"%1\"").arg(card.targetPlaylist)
                : card.alreadyInTarget
                ? qsTr("All %1 are already in \"%2\"").arg(card.tracks.length).arg(card.targetPlaylist)
                : qsTr("%1 of %2 are already in \"%3\" and stay as they are")
                    .arg(card.tracks.length - card.missingInTarget).arg(card.tracks.length).arg(card.targetPlaylist)
            Layout.alignment: Qt.AlignRight
        }

        Label {
            textFormat: Text.PlainText
            objectName: "dragLeftOutLabel"
            visible: card.leftOut.length > 0
            text: card.leftOut
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            Layout.preferredWidth: Math.min(implicitWidth, Theme.scaled(320))
            Layout.alignment: Qt.AlignRight
        }

        // Once dropped: what the drop would do, as a choice.
        RowLayout {
            objectName: "dropChoices"
            visible: card.confirming
            spacing: Theme.tightSpacing
            Layout.alignment: Qt.AlignRight
            Button {
                objectName: "dropAddButton"
                visible: !card.alreadyInTarget
                text: !card.several ? qsTr("Add to \"%1\"").arg(card.targetPlaylist)
                    : card.missingInTarget === 1 ? qsTr("Add 1 Track to \"%1\"").arg(card.targetPlaylist)
                    : qsTr("Add %1 Tracks to \"%2\"").arg(card.missingInTarget).arg(card.targetPlaylist)
                highlighted: true
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: qsTr("Hold Shift to add without popup")
                onClicked: {
                    // Asked for before the card lets go, so the page can
                    // hold the place open until the add is shown there.
                    const playlist = card.targetPlaylist;
                    card.addChosen(playlist);
                    card.close();
                }
            }
            Button {
                objectName: "dropMoveButton"
                visible: card.moveFrom.length > 0 && !card.alreadyInTarget
                text: !card.several ? qsTr("Move to \"%1\"").arg(card.targetPlaylist)
                    : card.missingInTarget === 1 ? qsTr("Move 1 Track to \"%1\"").arg(card.targetPlaylist)
                    : qsTr("Move %1 Tracks to \"%2\"").arg(card.missingInTarget).arg(card.targetPlaylist)
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: (card.several ? qsTr("Add to \"%1\" and take them out of \"%2\"")
                                            : qsTr("Add to \"%1\" and take it out of \"%2\"")).arg(card.targetPlaylist).arg(card.moveFrom)
                    + "\n" + (Qt.platform.os === "osx" ? qsTr("Hold \u2318 to move without popup")
                                                         : qsTr("Hold Ctrl to move without popup"))
                onClicked: {
                    const playlist = card.targetPlaylist;
                    const from = card.moveFrom;
                    card.moveChosen(playlist, from);
                    card.close();
                }
            }
            Button {
                objectName: "dropMoveToEndButton"
                // The order of several is not changed by a drag yet.
                visible: card.alreadyInTarget && !card.several
                text: qsTr("Move to the end")
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: qsTr("Move it to the end of \"%1\"").arg(card.targetPlaylist)
                onClicked: {
                    const playlist = card.targetPlaylist;
                    card.moveToEndChosen(playlist);
                    card.close();
                }
            }
            Button {
                objectName: "dropCancelButton"
                visible: card.alreadyInTarget
                text: qsTr("Cancel")
                highlighted: true
                onClicked: card.close()
            }
        }
    }

    // Browse's own spellings (ScanPage's formatBpm and formatDuration).
    function formatBpm(value) {
        const oneDecimal = value.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }
    function formatDuration(seconds) {
        const total = Math.round(seconds);
        const s = total % 60;
        return Math.floor(total / 60) + ":" + (s < 10 ? "0" : "") + s;
    }
}
