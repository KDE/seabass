// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import SeabassGui
import "common/HomeModel.js" as HomeModel

// A music folder (#458): the audio files of a folder of this
// computer, and of the folders inside it, to listen to. No library and no
// stick, so nothing here offers cue points, ratings or a track's details,
// and nothing in the folder is changed.
Page {
    id: root
    required property string folderPath
    // Files, or several folders, dropped on the window: listed in place of
    // folderPath, which is empty then, and played at once. Paths.
    property var droppedPaths: []
    // Web and network addresses dropped with them, which are only counted.
    property int droppedAddresses: 0
    // Dropped earlier and listed again, now that the page is opened anew:
    // what plays goes on, and nothing is started (#545).
    property bool droppedAgain: false
    // It has music, so the window opens this page with it again.
    signal droppedMusicListed(var paths, int addresses)
    // The window takes what is dropped on it while this page is in front.
    readonly property bool takesDroppedMusic: true
    required property var playbackController
    // Keeps the folders that are open, for the home's list.
    property var mediaController: null
    // What this page lists, by its key there.
    readonly property string entryKey: root.controller.dropped ? HomeModel.droppedKey()
        : HomeModel.folderKey(root.controller.folderPath)
    // What plays from now on was started here. A song already playing that is
    // in this list too stays the one's it was started from.
    signal playsFrom(string key)
    signal closeRequested(string key)
    // The window's, for what it has to say about a stick (#553).
    property var stickOffers: null
    // For the folder dialog's paths.
    required property var appSettingsController

    // Overridable so a test can hand in a fake; the real app never sets it.
    property var controller: realController

    FolderPlayerController {
        id: realController
    }

    Component.onCompleted: {
        if (root.droppedPaths.length > 0) {
            root.listDropped();
        } else {
            root.openFolder();
        }
    }
    // Off the stack the page lives on until its way out has played.
    StackView.onRemoved: root.leaveList()
    Component.onDestruction: root.leaveList()

    readonly property string playerFormat: "folder"
    readonly property int shownCount: root.controller.tracks.count
    readonly property bool searching: root.controller.searchText.trim().length > 0
    readonly property string progressText: {
        const files = root.controller.listCount;
        if (root.controller.scanning) {
            return "Looking for music...";
        }
        if (root.controller.readingPlaylist) {
            return "Reading the playlist...";
        }
        if (!root.controller.listed || files === 0) {
            return "";
        }
        const tracks = files === 1 ? "1 track" : files + " tracks";
        const found = root.searching ? root.shownCount + " of " + tracks : tracks;
        return root.controller.readingTags
            ? found + ". Reading titles and artists, " + root.controller.tagsDone + " of " + root.controller.tagsWanted + " done."
            : found;
    }

    // What the bar shows: how many files there are is not known until they
    // are all found.
    readonly property bool reading: root.controller.scanning || root.controller.readingPlaylist
        || (root.controller.listed && root.controller.readingTags)
    readonly property bool counts: root.controller.listed && !root.controller.readingPlaylist
        && root.controller.tagsWanted > 0

    // As its entry is called: the last part of its path, or all of it where
    // there is none ("/").
    readonly property string folderName: {
        const parts = root.controller.folderPath.split("/");  // path-ok: a folder of files
        return parts.filter((part) => part.length > 0).pop() ?? root.controller.folderPath;
    }

    function formatDuration(seconds) {
        if (!(seconds > 0)) {
            return "-";
        }
        const total = Math.round(seconds);
        const s = total % 60;
        return Math.floor(total / 60) + ":" + (s < 10 ? "0" : "") + s;
    }

    // The list as it is shown, sorted and searched, is what next and
    // previous walk, as on Browse: as long as the playing track is in it.
    // The music goes on past a search that hides the track, and past this
    // page: the player then gets a list of its own.
    // So it does past another list chosen here, a playlist or all tracks:
    // the list a track was played from goes on until one is played here.
    property bool followed: false
    readonly property bool playsFolder: root.playbackController !== null && root.playbackController.hasTrack
        && root.playbackController.currentFormat === root.playerFormat
    readonly property string noPlaylist: ""
    function playsThisList() {
        return root.playsFolder
            && root.playbackController.queuePlaylistPath() === root.controller.playlistPath;
    }
    function chooseList(playlistPath) {
        if (root.playsFolder && root.followed) {
            root.keepList();
        }
        root.controller.choosePlaylist(playlistPath);
        searchField.text = "";  // after: the list just kept was the one searched
        trackList.positionViewAtBeginning();
    }
    function offerQueue() {
        root.playbackController.setQueue(root.controller.tracks, root.playerFormat, "");
        root.followed = true;
    }
    function keepList() {
        root.followed = false;
        const list = root.controller.listToGoOnWith(root.playbackController.currentSourceId);
        if (list !== null) {
            root.playbackController.keepQueue(list, root.playerFormat, "");
        }
    }
    // Other rows: the track playing may have gone out of sight.
    function listChanged() {
        root.keepListIfHidden();
        root.offerIfInSight();
    }
    // A copy of the whole list, so not for each of the rows that come in
    // while tags are read: those hide no track.
    function keepListIfHidden() {
        if (root.playsThisList() && root.controller.rowOf(root.playbackController.currentSourceId) < 0) {
            root.keepList();
        }
    }
    function offerIfInSight() {
        if (!root.followed && root.playsThisList()
                && root.controller.rowOf(root.playbackController.currentSourceId) >= 0) {
            root.offerQueue();
        }
    }
    // The last tags settle a sort, also when the rows in sight stay as they are.
    readonly property bool allRead: root.controller.tagsWanted > 0
        && root.controller.tagsDone >= root.controller.tagsWanted
    onAllReadChanged: {
        if (root.allRead && root.controller.sortField.length > 0) {
            root.keepListIfHidden();
        }
    }
    // Before the list goes, with this page or for another folder's.
    function leaveList() {
        if (root.playsFolder && root.followed) {
            root.keepList();
        }
        root.controller.stop();
    }
    function playTrack(sourceId, filePath, title, artist, artworkPath) {
        root.offerQueue();
        root.playsFrom(root.entryKey);
        root.playbackController.load(root.playerFormat, "", sourceId, filePath, title, artist, artworkPath, [], "");
    }

    Connections {
        target: root.controller.tracks
        function onModelReset() { root.listChanged(); }
        function onLayoutChanged() { root.listChanged(); }  // a search with as many hits too
        function onRowsInserted() { root.offerIfInSight(); }
    }
    Connections {
        target: root.controller
        // A new order counts too when no row in sight moves for it.
        function onSortChanged() { root.keepListIfHidden(); }
    }
    Connections {
        target: root.playbackController
        // On to a track that is in sight: the list shown counts again.
        function onTrackChanged() {
            root.offerIfInSight();
        }
        // The list follows the player while the track it left is in sight;
        // scrolled elsewhere, it stays.
        function onAdvanced(previousSourceId) {
            const left = trackList.itemAtIndex(root.controller.rowOf(previousSourceId));
            const now = root.controller.rowOf(root.playbackController.currentSourceId);
            if (now >= 0 && left && left.y + left.height > trackList.contentY
                    && left.y < trackList.contentY + trackList.height) {
                trackList.positionViewAtIndex(now, ListView.Contain);
            }
        }
    }

    FolderDialog {
        id: anotherFolderDialog
        objectName: "anotherFolderDialog"
        title: "Open Music Folder"
        currentFolder: root.controller.dialogFolder.length > 0
            ? root.appSettingsController.toLocalFileUrl(root.controller.dialogFolder) : ""
        onAccepted: root.openAnotherFolder(
            root.appSettingsController.localPathFromUrl(selectedFolder.toString()))
    }
    function openAnotherFolder(path) {
        searchField.text = "";
        root.leaveList();
        root.droppedPaths = [];
        root.droppedAddresses = 0;
        root.folderPath = path;
        root.openFolder();
    }
    function openDropped(paths, addresses) {
        searchField.text = "";
        root.leaveList();
        root.droppedPaths = paths;
        root.droppedAddresses = addresses;
        root.droppedAgain = false;
        root.folderPath = "";
        root.listDropped();
    }
    function listDropped() {
        if (root.droppedPaths.some(path => EditSessionRegistry.readRefusal(path, "leave").length > 0)) {
            root.controller.stop();
        } else {
            root.controller.openDropped(root.droppedPaths, root.droppedAddresses);
        }
    }
    Connections {
        target: root.controller
        function onDroppedFolder(folderPath) { root.openAnotherFolder(folderPath); }
        // Dropped to be heard: the first of them that will play does.
        function onDroppedListed() {
            root.droppedMusicListed(root.droppedPaths, root.droppedAddresses);
            if (root.droppedAgain) {
                return;
            }
            trackList.forceLayout();
            const row = trackList.itemAtIndex(0);
            if (row) {
                root.offerQueue();
                root.playsFrom(root.entryKey);
                root.playbackController.loadOrNext(root.playerFormat, "", row.sourceId, row.filePath, row.title,
                                                   row.artist, row.artworkPath);
            }
        }
        function onProgressChanged() {
            if (root.controller.listed && !root.controller.dropped
                    && (root.controller.fileCount > 0 || root.controller.playlists.length > 0)) {
                if (root.appSettingsController.firstSteps === "new") {
                    root.appSettingsController.firstSteps = "ask";
                }
            }
        }
    }
    // Nothing is read from a stick a restore is replacing (#342): the
    // window says so, and takes this page away.
    function openFolder() {
        if (EditSessionRegistry.readRefusal(root.folderPath, "leave").length === 0) {
            // It gets its entry in the home's list, there or not; one that
            // is open under another name goes on under that one.
            const listed = root.folderPath.length > 0 ? root.mediaController?.openMusicFolder(root.folderPath) ?? "" : "";
            if (listed.length > 0) {
                root.folderPath = listed;
            }
            root.controller.openFolder(root.folderPath);
        } else {
            root.controller.stop();
        }
    }
    Connections {
        target: EditSessionRegistry
        function onStateChanged() {
            if ([root.folderPath, ...root.droppedPaths].some(
                    path => EditSessionRegistry.readRefusal(path, "leave").length > 0)) {
                root.controller.stop();
            }
        }
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else (see ScanPage.qml's header for why).
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing

            BackBreadcrumb {
                stack: root.StackView.view
                title: root.controller.dropped ? "Dropped Music" : root.folderName
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            Button {
                objectName: "anotherFolderButton"
                text: "Open Music Folder…"
                onClicked: anotherFolderDialog.open()
            }
            Button {
                objectName: "closeMusicButton"
                text: root.controller.dropped ? "Close Dropped Music" : "Close Music Folder"
                onClicked: root.closeRequested(root.entryKey)
                HoverHandler { id: closeMusicHover }
                ToolTip.visible: closeMusicHover.hovered
                ToolTip.text: "Takes it off the list on the start screen. Nothing is deleted."
            }
        }
    }

    // The lists to choose from: all of the folder, and its playlist files.
    readonly property var lists: [{path: root.noPlaylist, name: "All Tracks", detail: ""}].concat(root.controller.playlists)

    // The rows' columns, shared by their header.
    readonly property real coverSize: Theme.scaled(36)
    readonly property real timeWidth: Theme.scaled(64)
    readonly property real textWidth: Math.max(0, trackList.width - 2 * Theme.tightSpacing - 4 * Theme.rowSpacing
        - root.coverSize - root.timeWidth)
    readonly property real titleWidth: Math.floor(root.textWidth * 0.4)
    readonly property real artistWidth: Math.floor(root.textWidth * 0.3)
    readonly property real albumWidth: root.textWidth - root.titleWidth - root.artistWidth

    readonly property var columns: [
        {label: "Title", key: "title", width: root.titleWidth},
        {label: "Artist", key: "artist", width: root.artistWidth},
        {label: "Album", key: "album", width: root.albumWidth},
        {label: "Time", key: "duration", width: root.timeWidth},
    ]

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        // Asked once, with the first folder opened. Any answer ends it.
        AskStrip {
            objectName: "justPlayerQuestion"
            visible: root.appSettingsController.firstSteps === "ask"
            Layout.fillWidth: true
            title: "Is Seabass just your music player?"
            text: "Then Sync, Backup and the other tools for DJ sticks stay out of the way. You can change this "
                + "at any time in Preferences, Display."
            acceptText: "Just a Player"
            declineText: "I Use DJ Sticks Too"
            closable: true
            onAccepted: root.appSettingsController.justPlayer = true  // which ends it too
            onDeclined: root.appSettingsController.firstSteps = "done"
            onClosed: root.appSettingsController.firstSteps = "done"
        }
        StickOfferStrip {
            Layout.fillWidth: true
            offers: root.stickOffers
        }

        Label {
            objectName: "folderPathLabel"
            Layout.fillWidth: true
            text: root.controller.dropped ? "Dropped Music" : root.controller.folderPath
            textFormat: Text.PlainText
            elide: Text.ElideMiddle
            color: Theme.text
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: Theme.pageMargin

            // One tab stop, as the tracks: the arrow keys move, Enter chooses.
            ListView {
                id: playlistList
                objectName: "folderPlaylistList"
                Layout.fillHeight: true
                Layout.preferredWidth: Math.min(Theme.homeRailWidth, root.width * 0.3)
                visible: root.controller.playlists.length > 0
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                bottomMargin: Theme.pageEndCushion
                model: root.lists
                activeFocusOnTab: visible
                currentIndex: -1
                highlightMoveDuration: 0
                onActiveFocusChanged: {
                    if (activeFocus && currentIndex < 0) {
                        currentIndex = Math.max(0, root.lists.findIndex((list) => list.path === root.controller.playlistPath));
                    }
                }
                Keys.onReturnPressed: playlistList.currentItem?.choose()
                Keys.onEnterPressed: playlistList.currentItem?.choose()
                ScrollBar.vertical: BigScrollBar {}

                delegate: Rectangle {
                    id: listRow
                    objectName: "folderPlaylistRow"
                    required property int index
                    required property var modelData
                    readonly property bool chosen: listRow.modelData.path === root.controller.playlistPath
                    readonly property bool hasCursor: ListView.isCurrentItem && playlistList.activeFocus
                    function choose() {
                        root.chooseList(listRow.modelData.path);
                    }

                    width: ListView.view.width
                    height: listTexts.implicitHeight + 2 * Theme.tightSpacing
                    radius: Theme.cornerRadius
                    color: listRow.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd

                    Accessible.role: Accessible.ListItem
                    Accessible.name: listRow.modelData.detail.length > 0
                        ? listRow.modelData.name + ", " + listRow.modelData.detail : listRow.modelData.name
                    Accessible.selected: listRow.chosen
                    Accessible.onPressAction: listRow.choose()

                    RowHoverShade {
                        radius: listRow.radius
                        hovered: listHover.hovered
                        pressed: listMouse.pressed
                    }
                    HoverHandler { id: listHover }
                    ToolTip.visible: listHover.hovered && (listName.truncated || listDetail.truncated)
                    ToolTip.text: listRow.Accessible.name
                    MouseArea {
                        id: listMouse
                        anchors.fill: parent
                        onClicked: {
                            playlistList.currentIndex = listRow.index;
                            listRow.choose();
                        }
                    }
                    ColumnLayout {
                        id: listTexts
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: Theme.tightSpacing
                        anchors.rightMargin: Theme.tightSpacing
                        spacing: 0
                        Label {
                            id: listName
                            objectName: "playlistName"
                            Layout.fillWidth: true
                            text: listRow.modelData.name
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: Theme.text
                            font.weight: listRow.chosen ? Font.DemiBold : Font.Normal
                        }
                        Label {
                            id: listDetail
                            objectName: "playlistDetail"
                            Layout.fillWidth: true
                            visible: text.length > 0
                            text: listRow.modelData.detail
                            textFormat: Text.PlainText
                            elide: Text.ElideMiddle
                            font.pointSize: Theme.fontSmall
                            color: Theme.textMuted
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        visible: listRow.chosen || listRow.hasCursor
                        radius: listRow.radius
                        color: "transparent"
                        border.width: listRow.chosen ? 2 : 1
                        border.color: listRow.chosen ? Theme.accent : Theme.text
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: Theme.sectionSpacing

                // Of the list chosen, so beside the lists: above them they
                // would move under the mouse with each one chosen.
                ColumnLayout {
                    Layout.fillWidth: true
                    visible: progressLabel.text.length > 0 || notesLabel.text.length > 0
                    spacing: Theme.tightSpacing
                    Label {
                        textFormat: Text.PlainText
                        id: progressLabel
                        objectName: "progressLabel"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: root.progressText
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                    }
                    // Its room stays when it is done: the list would move
                    // under the mouse.
                    Item {
                        Layout.fillWidth: true
                        implicitHeight: readingBar.implicitHeight
                        ProgressTrack {
                            id: readingBar
                            objectName: "readingBar"
                            width: parent.width
                            barHeight: Theme.scaled(6)
                            visible: root.reading
                            indeterminate: !root.counts
                            value: root.counts ? root.controller.tagsDone / root.controller.tagsWanted : 0
                            Accessible.name: root.progressText
                        }
                    }
                    Label {
                        id: notesLabel
                        objectName: "notesLabel"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: root.controller.notes.join("\n")
                        textFormat: Text.PlainText  // has names out of a playlist file
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                    }
                }

                TextField {
                    id: searchField
                    objectName: "searchField"
                    Layout.fillWidth: true
                    visible: root.controller.fileCount > 0 || root.controller.listCount > 0
                    implicitHeight: Theme.compactControlHeight
                    placeholderText: "Search title, artist, album or file name"
                    Accessible.name: "Search this folder's music"
                    color: Theme.text
                    placeholderTextColor: Theme.textMuted
                    leftPadding: Theme.tightSpacing
                    rightPadding: clearSearchButton.visible ? clearSearchButton.width + Theme.tightSpacing : 0
                    background: Rectangle {
                        radius: Theme.cornerRadius
                        color: Theme.surface
                        border.color: searchField.activeFocus ? Theme.accent : Theme.border
                        border.width: 1
                    }
                    onTextChanged: root.controller.searchText = text
                    Keys.onEscapePressed: (event) => {
                        event.accepted = text.length > 0;
                        text = "";
                    }

                    IconToolButton {
                        id: clearSearchButton
                        objectName: "clearSearchButton"
                        visible: searchField.text.length > 0
                        anchors.right: parent.right
                        anchors.rightMargin: Theme.scaled(2)
                        anchors.verticalCenter: parent.verticalCenter
                        implicitWidth: Theme.iconSizeSmall + Theme.scaled(8)
                        implicitHeight: Theme.iconSizeSmall + Theme.scaled(8)
                        flat: true
                        text: "Clear search"
                        iconName: "edit-clear"
                        HoverHandler { id: clearSearchHover }
                        ToolTip.visible: clearSearchHover.hovered
                        ToolTip.text: text
                        // The field keeps the keyboard: cleared to type something else.
                        onClicked: {
                            searchField.forceActiveFocus();
                            searchField.text = "";
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    // The headers are as wide as the list has them: without this they
                    // would hold the list at the width it had, past a narrower page.
                    Layout.minimumWidth: 0
                    Layout.leftMargin: Theme.tightSpacing
                    Layout.rightMargin: Theme.tightSpacing
                    visible: root.shownCount > 0
                    spacing: Theme.rowSpacing
                    Item { implicitWidth: root.coverSize }
                    Repeater {
                        // By number, so that a resize moves the headers and does not
                        // make them anew under the pointer.
                        model: root.columns.length
                        delegate: SortableTableHeader {
                            required property int index
                            readonly property var column: root.columns[index]
                            objectName: column.key + "Header"
                            label: column.label
                            sortKey: column.key
                            sortField: root.controller.sortField
                            sortAscending: root.controller.sortAscending
                            unsortedName: root.controller.playlistPath.length > 0 ? "the order of the playlist" : "the order of the folder"
                            Layout.preferredWidth: column.width
                            onSortRequested: (key) => {
                                root.controller.sortByColumn(key);
                                trackList.positionViewAtBeginning();
                            }
                        }
                    }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    // One tab stop: the arrow keys choose a row, Enter plays it.
                    ListView {
                        id: trackList
                        objectName: "folderTrackList"
                        anchors.fill: parent
                        clip: true
                        bottomMargin: Theme.pageEndCushion
                        boundsBehavior: Flickable.StopAtBounds
                        model: root.controller.tracks
                        activeFocusOnTab: root.shownCount > 0
                        currentIndex: -1
                        highlightMoveDuration: 0
                        onActiveFocusChanged: {
                            if (activeFocus && currentIndex < 0 && count > 0) {
                                currentIndex = 0;
                            }
                        }
                        Keys.onReturnPressed: trackList.currentItem?.play()
                        Keys.onEnterPressed: trackList.currentItem?.play()
                        ScrollBar.vertical: BigScrollBar {}

                        delegate: Rectangle {
                            id: row
                            objectName: "folderTrackRow"
                            required property int index
                            required property string sourceId
                            required property string filePath
                            required property string title
                            required property string artist
                            required property string album
                            required property string artworkPath
                            required property double durationSeconds
                            readonly property bool hasCursor: ListView.isCurrentItem && trackList.activeFocus
                            function play() {
                                root.playTrack(row.sourceId, row.filePath, row.title, row.artist, row.artworkPath);
                            }

                            width: ListView.view.width
                            height: root.coverSize + 2 * Theme.tightSpacing
                            radius: Theme.cornerRadius
                            color: row.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd

                            Accessible.role: Accessible.ListItem
                            Accessible.name: row.artist.length > 0 ? row.title + ", " + row.artist : row.title
                            Accessible.onPressAction: row.play()

                            RowHoverShade {
                                radius: row.radius
                                hovered: rowHover.hovered
                                pressed: rowMouse.pressed
                            }
                            HoverHandler { id: rowHover }
                            MouseArea {
                                id: rowMouse
                                anchors.fill: parent
                                onClicked: trackList.currentIndex = row.index
                                onDoubleClicked: row.play()
                            }

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: Theme.tightSpacing
                                anchors.rightMargin: Theme.tightSpacing
                                spacing: Theme.rowSpacing

                                PlayableCover {
                                    id: rowCover
                                    objectName: "folderTrackCover"
                                    source: row.artworkPath
                                    implicitWidth: root.coverSize
                                    implicitHeight: root.coverSize
                                    playbackController: root.playbackController
                                    playSource: ({format: root.playerFormat, libraryPath: "", sourceId: row.sourceId})
                                    playFilePath: row.filePath
                                    rowHovered: rowHover.hovered
                                    // Said of a library's tracks only.
                                    damagedRemark: ""
                                    onPlayRequested: row.play()
                                }
                                Label {
                                    objectName: "rowTitle"
                                    Layout.preferredWidth: root.titleWidth
                                    text: row.title
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.text
                                    font.weight: rowCover.isCurrentTrack ? Font.DemiBold : Font.Normal
                                }
                                Label {
                                    objectName: "rowArtist"
                                    Layout.preferredWidth: root.artistWidth
                                    text: row.artist.length > 0 ? row.artist : "-"
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.textMuted
                                }
                                Label {
                                    objectName: "rowAlbum"
                                    Layout.preferredWidth: root.albumWidth
                                    text: row.album.length > 0 ? row.album : "-"
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.textMuted
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "rowTime"
                                    Layout.preferredWidth: root.timeWidth
                                    text: root.formatDuration(row.durationSeconds)
                                    color: Theme.textMuted
                                }
                            }

                            // The track loaded, and where the keyboard is.
                            Rectangle {
                                anchors.fill: parent
                                visible: rowCover.isCurrentTrack || row.hasCursor
                                radius: row.radius
                                color: "transparent"
                                border.width: rowCover.isCurrentTrack ? 2 : 1
                                border.color: rowCover.isCurrentTrack ? Theme.accent : Theme.text
                            }
                        }
                    }

                    EmptyState {
                        objectName: "cannotOpenState"
                        visible: root.controller.errorMessage.length > 0
                        iconName: "folder"
                        text: root.controller.errorMessage
                        actionText: "Open Music Folder…"
                        onActionTriggered: anotherFolderDialog.open()
                    }
                    EmptyState {
                        objectName: "noMusicState"
                        visible: root.controller.listed && root.controller.fileCount === 0
                            && root.controller.playlistPath.length === 0
                            && root.controller.errorMessage.length === 0
                        iconName: "folder"
                        text: "No music in this folder"
                        detail: "There are no audio files in it, nor in the folders inside it. Choose the folder your music is in."
                        actionText: "Open Music Folder…"
                        onActionTriggered: anotherFolderDialog.open()
                    }
                    EmptyState {
                        objectName: "playlistErrorState"
                        visible: root.controller.playlistError.length > 0
                        iconName: "view-list-details"
                        text: root.controller.playlistError
                        actionText: "Show All Tracks"
                        onActionTriggered: root.chooseList(root.noPlaylist)
                    }
                    EmptyState {
                        objectName: "noMatchState"
                        visible: root.controller.listCount > 0 && root.shownCount === 0 && root.searching
                        iconName: "edit-find"
                        text: "Nothing found for this search"
                        detail: root.controller.readingTags
                            ? "Titles and artists are still being read, so more may turn up. Or try fewer or other words."
                            : "Try fewer or other words."
                        actionText: "Clear Search"
                        onActionTriggered: searchField.text = ""
                    }
                }
            }
        }
    }
}
