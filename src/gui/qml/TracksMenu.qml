// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The menu of several selected tracks in Browse (#564); one track has
// ScanPage's trackMenu. An entry acts on those of the tracks it can, says on
// how many, and is one call for all of them. What is for one track only is
// listed greyed, so that nobody looks for it.
Menu {
    id: root
    // No opening animation, as ScanPage's menus: Fluent's grows the menu from
    // a third of its height and can leave it there (Qt 6.8.3).
    enter: Transition {}

    // The ScanPage it is a part of.
    required property var page
    // Where the entries of "Add to" are made: hidden, in the scene.
    required property Item entryHome
    // The stick's own playlists.
    property var playlistNames: []
    // The selected tracks as TrackListModel.selectedTracks() gives them, set
    // as the menu opens.
    property var tracks: []
    onClosed: root.tracks = []

    readonly property var edits: root.page.playlistEditController
    readonly property string playlist: root.page.shownPlaylist
    readonly property string onlyOne: qsTr("%1 (select one track)")

    // Rows of the import that still waits, as trackMenu's dontImportItem.
    readonly property var importing: {
        const waiting = new Set((root.page.stagedImport.rows ?? []).map(row => row.changeId));
        return root.tracks.filter(track => (track.importChangeId ?? "").length > 0 && waiting.has(track.importChangeId));
    }
    readonly property var removable: root.tracks.length > 0 && root.edits.pendingRevision >= 0
        ? root.page.removableTracks(root.tracks) : []
    // Staged to leave the playlist shown: with none left to remove, the
    // way back for them.
    readonly property var leaving: root.tracks.length > 0 && root.edits.pendingRevision >= 0
        ? root.page.leavingTracks(root.tracks) : []
    // In the playlist shown only because they are staged to be added.
    readonly property bool onlyStaged: root.removable.length > 0
        && root.removable.every(track => track.pendingAddition === true)
    readonly property var moved: root.removable.filter(track => track.pendingMove === true)
    readonly property var addable: root.tracks.filter(track => track.filePath.length > 0
        && track.streamingSource.length === 0 && track.pendingImport !== true && track.awaitingRead !== true
        && track.recording !== true)
    // "" while some can be added.
    readonly property string whyNoneAddable: root.addable.length > 0 || root.tracks.length === 0 ? ""
        : root.tracks.every(track => track.streamingSource.length > 0) ? qsTr("streaming tracks, no local file")
        : root.tracks.every(track => track.pendingImport === true) ? qsTr("after saving")
        : root.tracks.every(track => track.awaitingRead === true) ? qsTr("once the stick has been read again")
        : qsTr("not for these tracks")
    readonly property var targets: root.page.addTargetsFor(root.playlistNames, root.page.newPlaylistNames,
                                                           root.playlist.length > 0 ? [root.playlist] : [], root.playlist)
    readonly property string lastAdd: ("lastAddPlaylist" in root.edits)
        && root.targets.indexOf(root.edits.lastAddPlaylist) >= 0 ? root.edits.lastAddPlaylist : ""

    // "5 Tracks", or "4 of 5 Tracks" where the entry leaves some out.
    function countText(some) {
        return some.length === root.tracks.length ? qsTr("%1 Tracks").arg(some.length)
                                                  : qsTr("%1 of %2 Tracks").arg(some.length).arg(root.tracks.length);
    }
    // What is staged into and out of each playlist, a Set of files each.
    // Read once for all the entries below, and only while the menu has
    // tracks: the entries live as long as the page, and each read is of
    // everything that is staged.
    readonly property var stagedIn: root.tracks.length > 0 ? root.filesOf(root.page.pendingAdditions) : new Map()
    readonly property var stagedOut: root.tracks.length > 0 ? root.filesOf(root.edits.pendingRemovals) : new Map()
    function filesOf(byPlaylist) {
        const files = new Map();
        for (const playlist of Object.keys(byPlaylist ?? {})) {
            files.set(playlist, new Set(byPlaylist[playlist]));
        }
        return files;
    }
    // Those staged into the playlist, and those neither staged nor known to
    // be in it (trackMenu.holds() has the rule). Counted from the staged
    // edits, never asked track by track.
    function placesIn(playlist) {
        const staged = [];
        const left = [];
        if (root.addable.length === 0) {
            return {staged: staged, left: left};
        }
        const added = root.stagedIn.get(playlist) ?? new Set();
        const out = root.stagedOut.get(playlist) ?? new Set();
        for (const track of root.addable) {
            if (added.has(track.filePath)) {
                staged.push(track);
            } else if (root.page.librariesOnStick !== 1 || out.has(track.filePath)
                       || (track.playlistNames ?? []).indexOf(playlist) < 0) {
                left.push(track);
            }
        }
        return {staged: staged, left: left};
    }
    function toggleAdd(playlist) {
        const places = root.placesIn(playlist);
        if (places.left.length > 0) {
            root.page.addTracksToPlaylist(playlist, places.left, "");
        } else if (places.staged.length > 0) {
            root.edits.keepTracksOutOfPlaylist(playlist, root.page.asGiven(places.staged));
        }
    }
    // What taking the staged adds of `tracks` back is called: all of them
    // moves, they stay where they are, as trackMenu.takeBackText() has it.
    function takeBackText(playlist, tracks) {
        const moves = root.edits.pendingRevision >= 0 && ("movesAmong" in root.edits)
            && root.edits.movesAmong(playlist, root.page.asGiven(tracks)) === tracks.length;
        return (moves ? qsTr("Don't Move %1 to \"%2\"") : qsTr("Don't Add %1 to \"%2\""))
            .arg(root.countText(tracks)).arg(playlist);
    }

    component NotForSeveral: MenuItem {
        enabled: false
        height: visible ? implicitHeight : 0
    }

    MenuItem {
        objectName: "tracksCopyingNote"
        visible: root.page.copyingToStick
        enabled: false
        height: visible ? implicitHeight : 0
        contentItem: Label {
            textFormat: Text.PlainText
            text: root.page.copyRefusal
            wrapMode: Text.WordWrap
            color: Theme.textMuted
        }
        implicitWidth: Theme.scaled(320)
    }
    NotForSeveral {
        objectName: "tracksDetailsItem"
        text: root.onlyOne.arg(qsTr("Track Details"))
    }
    MenuSeparator {}
    NotForSeveral {
        objectName: "tracksMergeItem"
        text: root.onlyOne.arg(qsTr("Merge with another track..."))
    }
    NotForSeveral {
        objectName: "tracksFindMatchingItem"
        text: root.onlyOne.arg(qsTr("Find matching tracks"))
    }
    NotForSeveral {
        objectName: "tracksAnalysisItem"
        visible: root.page.trackImportEnabled
        text: root.onlyOne.arg(qsTr("Track Analysis"))
    }
    // One genre for all of them, by the dialog a playlist's menu opens. A
    // track Seabass does not edit is told of there, with why.
    MenuItem {
        objectName: "tracksGenreItem"
        visible: root.page.hasTrackEditing && ("tracksWithOwnGenre" in root.page.trackEditController)
        enabled: root.addable.length > 0 && !root.page.copyingToStick
        height: visible ? implicitHeight : 0
        text: root.addable.length > 0 ? qsTr("Set Genre of %1...").arg(root.countText(root.addable))
                                      : qsTr("Set Genre... (%1)").arg(root.whyNoneAddable)
        onTriggered: root.page.openSetTracksGenre(root.addable, root.tracks.length)
    }
    MenuItem {
        objectName: "tracksTakeBackGenreItem"
        readonly property var own: root.addable.length > 0 && root.page.hasTrackEditing
            && ("tracksWithOwnGenre" in root.page.trackEditController)
            && root.page.trackEditController.pendingRevision >= 0
            ? root.page.trackEditController.tracksWithOwnGenre(root.addable.map(track => track.filePath)) : []
        visible: own.length > 0
        enabled: visible && !root.page.copyingToStick
        height: visible ? implicitHeight : 0
        text: qsTr("Don't Set the Genre of %1").arg(root.countText(own))
        onTriggered: root.page.takeBackTrackGenres(own)
    }
    MenuSeparator {}
    MenuItem {
        objectName: "tracksDontImportItem"
        visible: root.importing.length > 0
        enabled: !root.page.copyingToStick
        height: visible ? implicitHeight : 0
        text: qsTr("Don't Import %1").arg(root.countText(root.importing))
        onTriggered: root.page.dropStagedRows(root.importing.map(track => track.importChangeId))
    }
    MenuItem {
        objectName: "tracksRemoveItem"
        readonly property bool keeps: root.removable.length === 0 && root.leaving.length > 0
        visible: root.removable.length > 0 || keeps
        enabled: !root.page.copyingToStick
        height: visible ? implicitHeight : 0
        text: keeps ? qsTr("Keep %1 in \"%2\"").arg(root.countText(root.leaving)).arg(root.playlist)
            : root.onlyStaged ? root.takeBackText(root.playlist, root.removable)
            : qsTr("Remove %1 from \"%2\"").arg(root.countText(root.removable)).arg(root.playlist)
        onTriggered: {
            if (keeps) {
                root.edits.keepTracksInPlaylist(root.playlist, root.page.asGiven(root.leaving));
            } else {
                root.page.removeTracks(root.playlist, root.removable);
            }
        }
    }
    MenuItem {
        objectName: "tracksKeepPositionItem"
        visible: root.moved.length > 0
        enabled: !root.page.copyingToStick
        height: visible ? implicitHeight : 0
        text: qsTr("Keep %1 at Their Places in \"%2\"").arg(root.countText(root.moved)).arg(root.playlist)
        onTriggered: root.edits.keepPositionsInPlaylist(root.playlist, root.page.asGiven(root.moved))
    }
    // Asks first (deleteTracksDialog); with all of them staged, the way back.
    MenuItem {
        objectName: "tracksDeleteItem"
        readonly property bool offered: "planDeleteTracks" in root.edits
        // A track that can be added to a playlist can be deleted: it has a
        // file, and is read from the stick.
        readonly property var staying: offered && root.edits.pendingRevision >= 0
            ? root.addable.filter(track => !root.edits.isTrackDeleteStaged(track.filePath)) : []
        readonly property var chosen: offered && root.edits.pendingRevision >= 0 && staying.length === 0
            ? root.addable.filter(track => root.edits.isTrackChosenForDelete(track.filePath)) : []
        visible: offered
        enabled: !root.page.copyingToStick && (staying.length > 0 || chosen.length > 0)
        height: visible ? implicitHeight : 0
        text: staying.length > 0 ? qsTr("Delete %1 from Stick...").arg(root.countText(staying))
            : chosen.length > 0 ? qsTr("Keep %1 on Stick").arg(root.countText(chosen))
            : qsTr("Delete from Stick... (%1)").arg(root.whyNoneAddable.length > 0 ? root.whyNoneAddable
                                                                                 : qsTr("they go with their playlist"))
        onTriggered: {
            if (staying.length > 0) {
                root.page.askToDelete(root.tracks, false);
            } else {
                root.edits.keepTracks(root.page.asGiven(chosen));
            }
        }
    }
    MenuSeparator {}
    NotForSeveral {
        objectName: "tracksAddToNoneItem"
        visible: root.whyNoneAddable.length > 0
        text: qsTr("Add to... (%1)").arg(root.whyNoneAddable)
    }
    MenuItem {
        objectName: "tracksAddToLastItem"
        readonly property var places: root.placesIn(root.lastAdd)
        readonly property bool takesBack: places.left.length === 0 && places.staged.length > 0
        visible: root.lastAdd.length > 0 && root.addable.length > 0
        enabled: !root.page.copyingToStick && (takesBack || places.left.length > 0)
        height: visible ? implicitHeight : 0
        text: takesBack ? root.takeBackText(root.lastAdd, places.staged)
            : places.left.length === 0 ? qsTr("Add to \"%1\" (all in it already)").arg(root.lastAdd)
            : qsTr("Add %1 to \"%2\"").arg(root.countText(places.left)).arg(root.lastAdd)
        onTriggered: root.toggleAdd(root.lastAdd)
    }

    // The submenu only while there is something to add, and somewhere: a
    // submenu cannot be hidden. Taken out, never destroyed.
    onAboutToShow: {
        let at = -1;
        for (let i = 0; i < root.count; ++i) {
            const item = root.itemAt(i);
            if (item !== null && item.subMenu === root.addToMenu) {
                at = i;
            }
        }
        const wanted = root.addable.length > 0 && root.targets.length > 0;
        if (wanted && at < 0) {
            root.addMenu(root.addToMenu);
        } else if (!wanted && at >= 0) {
            root.takeMenu(at);
        }
    }

    // Its entries are kept, one per playlist, moved in and out and never
    // destroyed: ScanPage's addToMenu says why, and why these are Maps.
    readonly property Menu addToMenu: Menu {
        id: submenu
        objectName: "tracksAddToMenu"
        enter: Transition {}
        title: qsTr("Add %1 to...").arg(root.countText(root.addable))
        property var entries: new Map()
        property var parked: new Map()

        Component {
            id: entryComponent
            MenuItem {
                id: entry
                property string playlist: ""
                objectName: "tracksAddTo_" + entry.playlist
                readonly property var places: root.placesIn(entry.playlist)
                readonly property bool allStaged: entry.places.left.length === 0 && entry.places.staged.length > 0
                readonly property bool held: root.addable.length > 0 && entry.places.left.length === 0
                    && entry.places.staged.length === 0
                enabled: !root.page.copyingToStick && !entry.held
                text: entry.held ? qsTr("%1 (all in it already)").arg(entry.playlist) : entry.playlist
                checkable: true
                checked: entry.allStaged
                onTriggered: {
                    root.toggleAdd(entry.playlist);
                    // A click flips `checked` itself; the staging says.
                    entry.checked = Qt.binding(() => entry.allStaged);
                }
            }
        }

        function indexOfEntry(item) {
            for (let i = 0; i < submenu.count; ++i) {
                if (submenu.itemAt(i) === item) {
                    return i;
                }
            }
            return -1;
        }
        function syncEntries() {
            const targets = root.targets;
            const wanted = new Set(targets);
            for (const [name, item] of Array.from(submenu.entries)) {
                if (!wanted.has(name)) {
                    submenu.takeItem(submenu.indexOfEntry(item));
                    item.visible = false;
                    submenu.parked.set(name, item);
                    submenu.entries.delete(name);
                }
            }
            for (let i = 0; i < targets.length; ++i) {
                const name = targets[i];
                const present = submenu.entries.get(name);
                if (present !== undefined) {
                    const at = submenu.indexOfEntry(present);
                    if (at !== i) {
                        submenu.moveItem(at, i);
                    }
                    continue;
                }
                let item = submenu.parked.get(name);
                if (item !== undefined) {
                    submenu.parked.delete(name);
                    item.visible = true;
                } else {
                    item = entryComponent.createObject(root.entryHome, {playlist: name});
                }
                submenu.entries.set(name, item);
                submenu.insertItem(i, item);
            }
        }
        Connections {
            target: root
            function onTargetsChanged() { submenu.syncEntries(); }
        }
        Component.onCompleted: submenu.syncEntries()
    }
}
