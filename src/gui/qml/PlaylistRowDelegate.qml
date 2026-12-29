// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One playlist row: name (elided) + track count, right-aligned in a
// slightly darker tone than the name -- same alternating-shading/hover/
// press/accent-border-when-current idiom trackListView's own delegate
// uses. Shared by PlaylistListView.qml (the left Pane / off-canvas
// Drawer) and the "This Playlist" ComboBox's own popup delegate in
// MatchingPage.qml, so both render identically instead of
// drifting apart.
Rectangle {
    id: root
    required property int index
    required property string name
    property int count: 0
    property bool isCurrent: false
    // Staged for deletion (Browse's playlist editing): the
    // name is struck through until Save deletes it or Keep takes it back.
    property bool pendingDelete: false
    // Staged to be created: in italics, "new" for a count, until Save
    // makes it.
    property bool pendingNew: false
    // Tracks staged into or out of it: bold italics, and the count it
    // will have after Save in parentheses.
    property bool edited: false
    property int countChange: 0
    // A dragged track (TrackDragItem) may be dropped here. While one
    // hovers, and while the drag card asks about the drop made here
    // (heldDropTarget), the row wears the current row's accent outline.
    property bool acceptsTrackDrop: false
    property bool heldDropTarget: false
    readonly property bool dropTarget: (trackDropArea.containsDrag && root.acceptsTrackDrop) || root.heldDropTarget
    signal trackDropped()
    // Audio files dragged in from the computer (Browse's track import)
    // may be dropped here; the row wears the same outline while they
    // hover.
    property bool acceptsFileDrop: false
    readonly property bool fileDropTarget: fileDropArea.containsDrag
    signal filesDropped(var urls)
    // Staged to be renamed, listed under the new name: in italics like a
    // new one, its count as it is (a rename alone changes no count, so it
    // shows none in parentheses).
    property bool pendingRename: false
    readonly property bool tracksEdited: root.edited && !(root.pendingRename && root.countChange === 0)
    // The playlist's small cover (ScanController.playlistThumbnails), left
    // of its name, where the host shows them (showsThumbnail); "" draws
    // the neutral tile, a playlist with no covers.
    property bool showsThumbnail: false
    property string thumbnailSource: ""
    // An icon in the cover's place, for a row that is no playlist and has
    // no covers to show (Browse's Own Recordings).
    property string iconName: ""
    // The keys held at the click that picks the row, set before picked().
    property int pickModifiers: Qt.NoModifier
    // The keyboard is on this row (PlaylistListView).
    property bool keyboardHere: false
    signal picked()
    // The playlist tree (PlaylistListView): the depth the row sits at, one
    // indent step per level, and whether it is a folder (a chevron at the
    // right end of the row, pointing down while it is open). `label` is
    // the text shown when it is not the whole name (a playlist in a folder
    // shows its own title). A flat list, such as the "This Playlist"
    // popup, sets none of this.
    property int depth: 0
    property string label: ""
    property bool isFolder: false
    property bool expanded: true
    // The chevron is a click target of its own (an Engine folder that holds
    // tracks is a playlist as well, and its row selects it).
    property bool chevronClickable: false
    signal chevronClicked()
    // A folder that holds the playlist shown while it is closed: the
    // current row's outline, quieter.
    property bool quietCurrent: false
    // A folder's own row has no count.
    property bool showsCount: true
    // Moving it in the tree (PlaylistListView): the row can be dragged
    // (dragEnabled), a drag of it is on (dragging; the row is dimmed), a
    // dragged row is held over this folder (moveDropTarget: the accent
    // outline), and it is staged to be moved (pendingMove: italics).
    property bool dragEnabled: false
    readonly property bool dragging: rowDrag.active
    property bool moveDropTarget: false
    property bool pendingMove: false
    // The pointer is down on a row that can be dragged away, or it is
    // being: the list under it must not scroll (Qt 6.8 on macOS scrolls it
    // before the drag handler takes over). Only while the handler still
    // holds a grab of the press: a press that another item takes over the
    // row (the drag card's trackDropDismissArea in Browse) ends without the
    // release reaching the handler, its centroid kept the button down, and
    // the list never scrolled again (#398).
    readonly property bool held: dragEnabled
        && ((rowDrag.centroid.pressedButtons !== Qt.NoButton && root.pressFollowed) || rowDrag.active)
    property bool pressFollowed: false
    signal rowDragStarted()
    signal rowDragMoved(point scenePosition)
    signal rowDragFinished()
    // A tick box before the name, where the host picks playlists to act
    // on (Beat Grids & Waveforms): checkState is the host's (Qt.Unchecked,
    // Qt.PartiallyChecked, Qt.Checked), and a click asks for the whole
    // playlist ticked, or for none of it once all of it is.
    property bool checkable: false
    property int checkState: Qt.Unchecked
    property bool checkEnabled: true
    property string checkTooltip: ""
    signal checkToggled(bool checked)
    // Right click, or a long press on touch: Browse offers its playlist
    // menu here. The Matching page's combo ignores it.
    signal contextRequested()
    // Set while that is asked by a long press: where in the row the finger is,
    // which is still down (ScanPage.popUpAt()).
    property var heldAt: undefined

    // What a playlist list needs for its summary (PlaylistListView):
    // whether the pointer is on this row, and a press or the wheel in it,
    // which put the summary away. The row has no popup of its own.
    readonly property bool rowHovered: rowHover.hovered
    // Where the pointer is while it is on the row, in scene coordinates.
    readonly property point hoverAt: rowHover.point.scenePosition
    signal summaryDismissed()

    // The same fallback the other two pickers needed. This delegate is
    // used inside a ComboBox popup on the Matching page as well as in a
    // plain list, and in the popup the rows are built through a
    // DelegateModel, where the ListView.view attachment comes back null.
    // implicitWidth for a row like this is nearly nothing, so the row
    // paints and cannot be clicked -- which is what the playlist picker
    // was doing under org.kde.desktop until tonight.
    width: ListView.view ? ListView.view.width
                         : (parent ? parent.width : implicitWidth)
    height: 32

    color: mouseArea.pressed ? Theme.rowPressed
        : rowHover.hovered ? Theme.rowHover
        : (root.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd)
    border.color: root.isCurrent || root.dropTarget || root.fileDropTarget || root.moveDropTarget ? Theme.accent
        : root.quietCurrent ? Qt.alpha(Theme.accent, 0.45) : "transparent"
    border.width: root.isCurrent || root.dropTarget || root.fileDropTarget || root.moveDropTarget ? 2
        : root.quietCurrent ? 1 : 0
    opacity: root.dragging ? 0.5 : 1
    radius: Theme.cornerRadius

    Rectangle {
        objectName: "playlistRowKeyboardRing"
        anchors.fill: parent
        // Inside the current row's outline, with the row showing between the
        // two; whole pixels of the screen, as the waveform's ring.
        anchors.margins: Theme.snap(4)
        visible: root.keyboardHere
        color: "transparent"
        radius: Math.max(0, Theme.cornerRadius - anchors.margins)
        border.width: Math.max(1, Theme.snap(1))
        border.color: Theme.text
    }

    MouseArea {
        id: mouseArea
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onClicked: mouse => {
            if (mouse.button === Qt.RightButton) {
                root.contextRequested();
                return;
            }
            root.pickModifiers = mouse.modifiers;
            root.picked();
        }
        onPressAndHold: mouse => {
            root.heldAt = {x: mouse.x, y: mouse.y, held: true};
            root.contextRequested();
            root.heldAt = undefined;
        }
        onPressed: root.summaryDismissed()
        // Passed on, so the list still scrolls.
        onWheel: wheel => {
            root.summaryDismissed();
            wheel.accepted = false;
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 8 + root.depth * Theme.iconSizeSmall
        // Clear of the list's scrollbar (BigScrollBar, 10 px, drawn over
        // the content): the track counts are right-aligned, so without
        // this the bar sat on top of the numbers.
        anchors.rightMargin: 8 + Theme.scaled(10)
        spacing: 6
        SeabassCheckBox {
            id: rowCheck
            objectName: "playlistRowCheck"
            visible: root.checkable
            Layout.alignment: Qt.AlignVCenter
            // Every side, not `padding`: a style that sets a side itself
            // (FluentWinUI3 does) wins over it.
            leftPadding: 0
            rightPadding: 0
            topPadding: 0
            bottomPadding: 0
            enabled: root.checkEnabled
            checkState: root.checkState
            ToolTip.visible: hovered && root.checkTooltip.length > 0
            ToolTip.delay: 400
            ToolTip.text: root.checkTooltip
            onClicked: {
                // The host's state decides; the click only asks.
                const wanted = root.checkState !== Qt.Checked;
                rowCheck.checkState = Qt.binding(() => root.checkState);
                root.checkToggled(wanted);
            }
        }
        PlaylistThumbnail {
            id: thumbnailTile
            objectName: "playlistThumbnailTile"
            visible: root.showsThumbnail && root.iconName.length === 0
            Layout.preferredWidth: implicitWidth
            Layout.preferredHeight: implicitHeight
            Layout.alignment: Qt.AlignVCenter
            source: root.showsThumbnail ? root.thumbnailSource : ""
        }
        // As wide as the tile it stands for, so the names stay on one line.
        // Made only for a row that has one: every playlist row of every
        // host would load an icon it never shows.
        Loader {
            objectName: "playlistRowIcon"
            active: root.showsThumbnail && root.iconName.length > 0
            visible: active
            Layout.preferredWidth: thumbnailTile.implicitWidth
            Layout.preferredHeight: thumbnailTile.implicitHeight
            Layout.alignment: Qt.AlignVCenter
            sourceComponent: Item {
                SeabassIcon {
                    anchors.centerIn: parent
                    iconName: root.iconName
                    size: Math.min(parent.width, parent.height) * 0.75
                    color: Theme.textMuted
                }
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "playlistRowName"
            text: root.label.length > 0 ? root.label : root.name
            Layout.fillWidth: true
            elide: Text.ElideRight
            font.strikeout: root.pendingDelete
            font.italic: root.pendingNew || root.edited || root.pendingRename || root.pendingMove
            font.bold: root.tracksEdited
            color: root.pendingDelete || root.pendingNew || root.pendingRename || root.pendingMove ? Theme.textMuted : Theme.text
        }
        Label {
            textFormat: Text.PlainText
            objectName: "playlistRowCount"
            visible: root.showsCount
            text: root.pendingNew ? (root.countChange > 0 ? qsTr("new (%1)").arg(root.countChange) : qsTr("new"))
                : root.tracksEdited ? qsTr("%1 (%2)").arg(root.count).arg(root.count + root.countChange)
                : root.count
            color: Qt.darker(Theme.textMuted, 1.3)
            font.pointSize: Theme.fontSmall
            horizontalAlignment: Text.AlignRight
        }
        // The chevron of a folder, at the right end of the row: a column
        // of its own before the names would cost every row that width.
        // Made only for a folder.
        Loader {
            objectName: "playlistRowChevron"
            active: root.isFolder
            visible: root.isFolder
            Layout.preferredWidth: Theme.iconSizeSmall
            Layout.preferredHeight: Theme.iconSizeSmall
            Layout.alignment: Qt.AlignVCenter
            sourceComponent: Item {
                SeabassIcon {
                    anchors.centerIn: parent
                    iconName: root.expanded ? "arrow-down" : "arrow-right"
                    size: Theme.iconSizeSmall * 0.75
                    color: Theme.textMuted
                }
                MouseArea {
                    objectName: "playlistRowChevronArea"
                    anchors.fill: parent
                    enabled: root.chevronClickable
                    onClicked: root.chevronClicked()
                }
            }
        }
    }

    DropArea {
        id: trackDropArea
        objectName: "playlistTrackDropArea"
        anchors.fill: parent
        enabled: root.acceptsTrackDrop
        keys: ["seabass/track"]
        // The page's drag card only (the drag contract): a system drag of
        // that type from elsewhere is not taken here.
        onEntered: drag => {
            if (!drag.source || drag.source.sourceId === undefined) {
                drag.accepted = false;
            }
        }
        onDropped: drop => {
            drop.accept(Qt.CopyAction);
            root.trackDropped();
        }
    }

    DropArea {
        id: fileDropArea
        objectName: "playlistFileDropArea"
        anchors.fill: parent
        enabled: root.acceptsFileDrop
        keys: ["text/uri-list"]
        onDropped: drop => {
            if (drop.hasUrls) {
                drop.accept(Qt.CopyAction);
                root.filesDropped(drop.urls);
            }
        }
    }

    // Dragging the row (a playlist or folder) to another place in the tree:
    // it moves nothing itself, the list works out where the pointer is.
    // Past the drag threshold only, so a click still picks or toggles; the
    // handler takes over from the list's flick and from the click area.
    DragHandler {
        id: rowDrag
        objectName: "playlistRowDrag"
        enabled: root.dragEnabled
        target: null
        acceptedButtons: Qt.LeftButton
        grabPermissions: PointerHandler.CanTakeOverFromAnything
        onActiveChanged: active ? root.rowDragStarted() : root.rowDragFinished()
        onGrabChanged: transition => root.pressFollowed = transition === PointerDevice.GrabPassive
            || transition === PointerDevice.GrabExclusive
        onCentroidChanged: {
            if (active) {
                root.rowDragMoved(centroid.scenePosition);
            }
        }
    }

    // The row's hover, for its shading and its summary. A handler, not
    // the MouseArea's own hover: under org.kde.desktop a Label carries a
    // HoverHandler of its own, and the MouseArea under the row's labels
    // never hears the pointer arrive, so the row shaded only in its
    // margins.
    HoverHandler { id: rowHover }
}
