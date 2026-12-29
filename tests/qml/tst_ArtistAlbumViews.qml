// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// "Artists" and "Albums" in Browse's sidebar (#554): lists made of the
// tracks' tags. What they list, that they take nothing (no drop, no rename,
// no delete, no "Remove from"), and that a track dragged from one goes to a
// playlist. Which tracks make one album is in tests/track_views_test.cpp.
//
// Six held tracks by "Held Artist", 1000 to 1005 by turns on "Even Side" and
// "Odd Side", in "Held Playlist"; the first two in "Some" as well.
TestCase {
    id: testCase
    name: "ArtistAlbumViews"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    Component {
        id: pageComponent
        ScanPage {}
    }
    Component {
        id: scanComponent
        ScanController {}
    }
    Component {
        id: listComponent
        PlaylistListView {
            width: 300
            height: 500
            canCreate: true
            trackDropsEnabled: true
            fileDropsEnabled: true
        }
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }
    Component {
        id: fakeEditsComponent
        QtObject {
            id: fake
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: ["Fresh"]
            property var pendingAdditions: ({})
            property var pendingRemovals: ({})
            property var pendingMoves: ({})
            property var calls: []
            signal pendingChanged()
            signal deleteTrackPlanned(var plan)
            function numbers(tracks) {
                return tracks.map(track => track.filePath.replace(/^.*held-/, "").replace(".mp3", "")).join(",");
            }
            function addTracksToPlaylist(rekordboxPath, enginePath, playlist, tracks, moveFrom, titles, moveFromTitles) {
                calls.push((moveFrom.length > 0 ? "move from " + moveFrom : "add") + " to " + playlist + ": "
                           + numbers(tracks));
                return true;
            }
            function addToPlaylist(rekordboxPath, enginePath, playlist, filePath) {
                calls.push("add to " + playlist + ": " + numbers([{filePath: filePath}]));
                return true;
            }
            function moveInPlaylist() { calls.push("reorder"); return true; }
            function removeFromPlaylist() { calls.push("remove"); return true; }
            function removeTracksFromPlaylist() { calls.push("remove"); return true; }
            function preparesDeleteQuestion() { return false; }
            function planDeleteTrack(rekordboxPath, enginePath, filePath, title) {
                calls.push("plan");
                deleteTrackPlanned({filePath: filePath, title: title, libraries: ["rekordbox"], playlists: [],
                                    named: [], megabytes: 3});
                return true;
            }
            function isTrackChosenForDelete() { return false; }
            function isTrackDeleteStaged() { return false; }
            function isRemovalStaged() { return false; }
            function isAdditionStaged() { return false; }
        }
    }

    property string lastPlaylistBefore: ""
    function init() {
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
        realAppSettings.deleteKeyAction = "ask";
    }
    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        browseFixture.restore();
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    function makePage(trackCount, morePlaylists) {
        const count = trackCount ?? 6;
        browseFixture.holdCues(count, false, true, "", "Some@0-1" + (morePlaylists ?? ""));
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const edits = createTemporaryObject(fakeEditsComponent, testCase);
        page.playlistEditController = edits;
        const controller = findChild(page, "scanController");
        const t = {page: page, controller: controller, tracks: controller.tracks, edits: edits,
                   list: findChild(page, "trackListView"), sidebar: findChild(page, "playlistList"),
                   filter: findChild(page, "playlistFilterField"), card: findChild(page, "trackDragItem"),
                   badge: findChild(page, "folderReadOnlyBadge")};
        tryCompare(t.list, "count", count, 60000);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false, 60000);
        // A slow machine must not open the playlist on the way.
        t.sidebar.springLoadDelay = 60000;
        waitForRendering(page);
        return t;
    }

    function nameOf(t, key) {
        return t.sidebar.isViewKey(key) ? t.controller.viewRow(key).name : key;
    }
    function names(t) {
        return t.sidebar.model.map(key => nameOf(t, key)).join("|");
    }
    function sidebarRow(t, name) {
        const at = t.sidebar.model.findIndex(key => nameOf(t, key) === name);
        verify(at >= 0, name + " is listed");
        t.sidebar.positionViewAtIndex(at, ListView.Contain);
        verify(waitForPolish(t.page.Window.window), "laid out");
        const row = t.sidebar.itemAtIndex(at);
        verify(row !== null, name + " has a row");
        return row;
    }
    function clickSidebar(t, name, button) {
        const row = sidebarRow(t, name);
        mouseClick(row, row.width * 0.5, row.height / 2, button ?? Qt.LeftButton);
    }
    function show(t, folder, name) {
        clickSidebar(t, folder);
        clickSidebar(t, name);
        compare(t.page.viewLabel, name);
    }
    function trackRow(t, index) {
        verify(waitForPolish(t.page.Window.window), "laid out");
        tryVerify(() => t.list.itemAtIndex(index) !== null && t.list.itemAtIndex(index).height > 0, 5000);
        return t.list.itemAtIndex(index);
    }
    function clickTrack(t, index, button, modifiers) {
        const row = trackRow(t, index);
        mouseClick(row, 200, row.height / 2, button ?? Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    function titles(t) {
        const shown = [];
        for (let i = 0; i < t.tracks.trackCount(); ++i) {
            shown.push(t.tracks.trackAt(i).title.replace("Held Track ", ""));
        }
        return shown.join(",");
    }
    function menuEntry(menu, name) {
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (item !== null && item.objectName === name) {
                return item;
            }
        }
        return null;
    }
    // Pressed on the row and past the threshold: the drag is on.
    function lift(row) {
        mousePress(row, 200, row.height / 2, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, 200 - 6 * i, row.height / 2 + 2 * i, 0, Qt.LeftButton);
        }
    }
    function moveOver(row, target) {
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 4; i >= 0; --i) {
            mouseMove(row, p.x + i * 6 + 1, p.y, 0, Qt.LeftButton);
        }
    }
    function dropOn(row, target) {
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton);
    }

    // ---- The list ----

    function test_closedToBeginWith() {
        const t = makePage();
        compare(names(t), "All tracks|Artists|Albums|Fresh|Held Playlist|Some");
        compare(t.page.viewShown, false);
        compare(t.sidebar.currentIndex, 0);
        const artists = sidebarRow(t, "Artists");
        compare(artists.isFolder, true);
        compare(artists.expanded, false);
        compare(artists.iconName, "folder");
        compare(artists.count, 1, "the number of artists");
        compare(sidebarRow(t, "Albums").count, 2);
    }

    function test_oneIsOpenAtATime() {
        const t = makePage();
        clickSidebar(t, "Artists");
        compare(names(t), "All tracks|Artists|Held Artist|Albums|Fresh|Held Playlist|Some");
        compare(sidebarRow(t, "Artists").expanded, true);
        compare(sidebarRow(t, "Held Artist").depth, 1);
        compare(sidebarRow(t, "Held Artist").count, 6);
        compare(t.list.count, 6, "opening shows nothing else");
        compare(t.page.viewShown, false);
        clickSidebar(t, "Albums");
        compare(names(t), "All tracks|Artists|Albums|Even Side|Odd Side|Fresh|Held Playlist|Some");
        clickSidebar(t, "Albums");
        compare(names(t), "All tracks|Artists|Albums|Fresh|Held Playlist|Some");
    }

    function test_aNameListsItsTracks() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        tryCompare(t.list, "count", 3);
        compare(titles(t), "1001,1003,1005");
        compare(t.page.currentPlaylistLabel, "Odd Side");
        compare(t.page.shownPlaylist, "", "it is no playlist");
        verify(sidebarRow(t, "Odd Side").isCurrent);
        verify(!sidebarRow(t, "All tracks").isCurrent);
        compare(t.sidebar.currentIndex, t.sidebar.model.indexOf(t.page.shownView));
        verify(t.badge.visible, "said to be read only");
        verify(t.badge.tipText.indexOf("cannot be changed here") > 0);
        compare(t.page.unsortedOrderName, "album by album, in the order of the files");
        // Closed over it, the folder says where it is.
        clickSidebar(t, "Albums");
        verify(sidebarRow(t, "Albums").quietCurrent);
        compare(t.list.count, 3);
        // By album, whatever the artist.
        show(t, "Artists", "Held Artist");
        tryCompare(t.list, "count", 6);
        compare(titles(t), "1000,1002,1004,1001,1003,1005", "album by album");
        // The search looks in it.
        t.controller.search("1003");
        tryCompare(t.list, "count", 1);
        t.controller.search("");
        tryCompare(t.list, "count", 6);
    }

    function test_anotherListLeavesIt() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        clickSidebar(t, "Some");
        tryCompare(t.list, "count", 2);
        compare(t.page.viewShown, false);
        compare(t.badge.visible, false);
        verify(sidebarRow(t, "Some").isCurrent);
        compare(findChild(t.page, "trackDropArea").enabled, true);
        clickSidebar(t, "Even Side");
        tryCompare(t.list, "count", 3);
        clickSidebar(t, "All tracks");
        tryCompare(t.list, "count", 6);
        compare(t.page.viewShown, false);
        verify(sidebarRow(t, "All tracks").isCurrent);
    }

    function test_theFilterFindsNames() {
        const t = makePage();
        t.filter.text = "SIDE";
        tryCompare(t.sidebar, "count", 4);
        compare(names(t), "All tracks|Albums|Even Side|Odd Side", "in a closed folder, case aside");
        compare(sidebarRow(t, "Albums").expanded, true);
        clickSidebar(t, "Albums");
        compare(t.sidebar.count, 4, "held open while the filter is on");
        clickSidebar(t, "Even Side");
        tryCompare(t.list, "count", 3);
        t.filter.text = "held";
        tryCompare(t.sidebar, "count", 4);
        compare(names(t), "All tracks|Held Playlist|Artists|Held Artist", "the playlists first");
        compare(t.sidebar.currentIndex, -1, "what is shown is filtered out");
        compare(t.list.count, 3, "and still shown");
        t.filter.text = "";
        tryCompare(t.sidebar, "count", 6);
        compare(t.page.viewLabel, "Even Side");
    }

    // ---- What they do not take ----

    function test_nothingOfThemCanBeChanged() {
        const t = makePage();
        clickSidebar(t, "Albums");
        for (const name of ["Artists", "Albums", "Even Side", "Odd Side"]) {
            const row = sidebarRow(t, name);
            compare(row.isView, true, name);
            compare(row.playlist, "", name);
            compare(row.acceptsTrackDrop, false, name + " takes no track");
            compare(row.acceptsFileDrop, false, name + " takes no file");
            compare(row.treeIndex, -1, name + " is no row of the tree, which is what can be dragged");
            compare(row.hasSummary, false, name);
            compare(row.pendingDelete || row.pendingRename || row.edited || row.pendingNew, false, name);
            clickSidebar(t, name, Qt.RightButton);
            for (const menu of ["playlistMenu", "folderMenu", "trackMenu"]) {
                const found = findChild(t.page, menu);
                verify(found !== null, menu);
                compare(found.visible, false, name + " has no " + menu);
            }
        }
        compare(sidebarRow(t, "Held Playlist").acceptsFileDrop, t.sidebar.fileDropsEnabled, "a playlist does");
    }

    function test_theListTakesNoDrop() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        compare(findChild(t.page, "trackDropArea").enabled, false);
        // Dragged within the list: no other order, and no question.
        const row = trackRow(t, 0);
        const target = trackRow(t, 2);
        lift(row);
        moveOver(row, target);
        dropOn(row, target);
        compare(t.card.confirming, false);
        compare(t.edits.calls.join("; "), "");
        compare(titles(t), "1001,1003,1005");
    }

    function test_theMenuHasNoRemove() {
        const t = makePage();
        const menu = findChild(t.page, "trackMenu");
        clickSidebar(t, "Some");
        clickTrack(t, 0, Qt.RightButton);
        tryCompare(menu, "opened", true);
        compare(menuEntry(menu, "removeFromPlaylistItem").visible, true, "a playlist's has");
        menu.close();
        tryCompare(menu, "visible", false);

        show(t, "Albums", "Odd Side");
        tryCompare(t.list, "count", 3);
        clickTrack(t, 0, Qt.RightButton);
        tryCompare(menu, "opened", true);
        compare(menu.row.title, "Held Track 1001");
        compare(menuEntry(menu, "removeFromPlaylistItem").visible, false);
        compare(menuEntry(menu, "keepPositionItem").visible, false);
        compare(menuEntry(menu, "deleteTrackItem").visible, true, "the delete from the stick stays");
        menu.close();
        tryCompare(menu, "visible", false);

        const several = findChild(t.page, "tracksMenu");
        clickTrack(t, 0);
        clickTrack(t, 2, Qt.LeftButton, Qt.ShiftModifier);
        clickTrack(t, 2, Qt.RightButton);
        tryCompare(several, "opened", true);
        compare(menuEntry(several, "tracksRemoveItem").visible, false);
        several.close();
        tryCompare(several, "visible", false);
    }

    // The Delete key means the stick here, as with no playlist shown.
    function test_theDeleteKeyTakesNothingOut() {
        const t = makePage();
        show(t, "Artists", "Held Artist");
        clickTrack(t, 1);
        keyClick(Qt.Key_Delete);
        const dialog = findChild(t.page, "deleteTrackDialog");
        tryCompare(dialog, "opened", true);
        compare(findChild(t.page, "deleteKeyDialog").visible, false);
        compare(t.edits.calls.join("; "), "plan");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // ---- What can be done from them ----

    // The names fold away while tracks are dragged: the playlists are below.
    function test_tracksGoFromItToAPlaylist() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        tryCompare(t.list, "count", 3);
        clickTrack(t, 0);
        clickTrack(t, 1, Qt.LeftButton, Qt.ShiftModifier);
        const folds = createTemporaryObject(spyComponent, testCase, {target: t.sidebar, signalName: "viewsFoldedChanged"});
        const row = trackRow(t, 0);
        lift(row);
        compare(t.page.dragging, true);
        compare(names(t), "All tracks|Artists|Albums|Fresh|Held Playlist|Some", "folded");
        const target = sidebarRow(t, "Fresh");
        moveOver(row, target);
        dropOn(row, target);
        compare(t.card.confirming, true);
        compare(folds.count, 1, "folded still, and never open in between");
        compare(t.sidebar.viewsFolded, true);
        compare(findChild(t.card, "dropMoveButton").visible, false, "there is no playlist to move out of");
        const add = findChild(t.card, "dropAddButton");
        verify(waitForPolish(findChild(t.card, "dropChoices")), "the card's buttons are laid out");
        compare(add.visible, true);
        add.clicked();
        tryCompare(t.card, "visible", false);
        compare(t.edits.calls.join("; "), "add to Fresh: 1001,1003");
        compare(names(t), "All tracks|Artists|Albums|Even Side|Odd Side|Fresh|Held Playlist|Some", "open again");
        compare(folds.count, 2);
        compare(t.page.viewLabel, "Odd Side");
        compare(t.list.count, 3);
    }

    // Scrolled down to the playlists, the one at the top stays there while
    // the names above fold, and the place is back after the drag.
    function test_theScrolledSidebarStaysWhereItIs() {
        let more = "";
        for (let i = 10; i < 50; ++i) {
            more += "|Crate " + i;
        }
        const t = makePage(6, more);
        show(t, "Albums", "Odd Side");
        tryCompare(t.list, "count", 3);
        t.sidebar.positionViewAtIndex(t.sidebar.model.indexOf("Crate 20"), ListView.Beginning);
        verify(waitForPolish(t.page.Window.window), "laid out");
        const nameAtTop = () => nameOf(t, t.sidebar.model[t.sidebar.indexAt(1, t.sidebar.contentY + 1)]);
        compare(nameAtTop(), "Crate 20");
        const before = t.sidebar.contentY - t.sidebar.originY;
        const row = trackRow(t, 0);
        lift(row);
        compare(t.sidebar.viewsFolded, true);
        compare(nameAtTop(), "Crate 20", "under the same place");
        keyClick(Qt.Key_Escape);
        compare(t.page.dragging, false);
        mouseRelease(row, 170, row.height / 2, Qt.LeftButton);
        tryCompare(t.sidebar, "viewsFolded", false);
        fuzzyCompare(t.sidebar.contentY - t.sidebar.originY, before, 1);
        compare(nameAtTop(), "Crate 20");
    }

    // ---- Files from the computer ----

    readonly property var files: ["file:///home/dj/a.mp3", "file:///home/dj/b.wav"]
    // The list by itself on a library: what it hands on is all that counts.
    function makeFileList() {
        browseFixture.holdCues(6, false, true, "", "Some@0-1");
        browseFixture.releaseCues();
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 10000);
        const list = createTemporaryObject(listComponent, testCase, {scanController: scan});
        waitForRendering(list);
        return {page: list, sidebar: list, controller: scan,
                dropped: createTemporaryObject(spyComponent, testCase, {target: list, signalName: "filesDropped"}),
                forNew: createTemporaryObject(spyComponent, testCase, {target: list, signalName: "filesDroppedForNew"})};
    }

    function test_filesFoldTheNamesAway() {
        const t = makeFileList();
        clickSidebar(t, "Albums");
        compare(names(t), "All tracks|Artists|Albums|Even Side|Odd Side|Held Playlist|Some");
        browseFixture.holdFiles(sidebarRow(t, "Even Side"), files);
        tryCompare(t.sidebar, "viewsFolded", true);
        compare(names(t), "All tracks|Artists|Albums|Held Playlist|Some");
        verify(browseFixture.holdFiles(sidebarRow(t, "Some"), files), "a playlist takes them");
        verify(browseFixture.letGoOfFiles());
        compare(t.dropped.count, 1);
        compare(t.dropped.signalArguments[0][0], "Some");
        compare(t.forNew.count, 0);
        compare(findChild(t.sidebar, "fileDragEnd").interval, 1, "at once after a drop");
        tryCompare(t.sidebar, "viewsFolded", false);
        compare(names(t), "All tracks|Artists|Albums|Even Side|Odd Side|Held Playlist|Some", "open again");

        // Taken away again: open after a moment.
        browseFixture.holdFiles(sidebarRow(t, "Held Playlist"), files);
        tryCompare(t.sidebar, "viewsFolded", true);
        browseFixture.takeFilesAway();
        compare(findChild(t.sidebar, "fileDragEnd").interval, 2000, "they may come back");
        tryCompare(t.sidebar, "viewsFolded", false);
        compare(t.dropped.count, 1);
    }

    function test_noViewTakesFiles() {
        const t = makeFileList();
        // A filter lists the names, with nothing folded.
        t.sidebar.searchQuery = "side";
        for (const name of ["Albums", "Even Side"]) {
            verify(!browseFixture.holdFiles(sidebarRow(t, name), files), name + " refuses them");
            verify(!browseFixture.letGoOfFiles(), name + " takes none");
        }
        t.sidebar.searchQuery = "";
        verify(!browseFixture.holdFiles(sidebarRow(t, "Artists"), files));
        verify(!browseFixture.letGoOfFiles());
        compare(t.dropped.count, 0);
        compare(t.forNew.count, 0, "nor are they for a new playlist");
        // Below the last row they are.
        verify(browseFixture.holdFiles(t.sidebar, files, t.sidebar.height - 5));
        verify(browseFixture.letGoOfFiles());
        compare(t.forNew.count, 1);
    }

    // ---- Read again ----

    function test_aRereadKeepsIt() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        const revision = t.controller.viewsRevision;
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        compare(t.page.viewLabel, "Odd Side");
        tryCompare(t.list, "count", 3);
        compare(t.controller.viewsRevision, revision, "the same names: nothing to list anew");
        verify(sidebarRow(t, "Odd Side").isCurrent, "and its folder is open still");
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false, 30000);
        compare(t.list.count, 3, "with the cues in");

        // Gone from the stick: back to all of it.
        browseFixture.holdCues(1, false, true);
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        compare(t.page.viewShown, false);
        tryCompare(t.list, "count", 1);
        verify(t.controller.viewsRevision > revision);
        browseFixture.releaseCues();
    }

    // A read that fails leaves the rows listed as they were: what is said to
    // be shown stays with them, a playlist as an album.
    function test_aFailedRereadShowsWhatIsListed() {
        const t = makePage();
        const dialog = findChild(t.page, "scanErrorDialog");
        show(t, "Albums", "Odd Side");
        tryCompare(t.list, "count", 3);
        browseFixture.failReading(false);
        t.page.rescan();
        compare(t.page.viewShown, false, "left while it is read");
        tryCompare(dialog, "opened", true, 10000);
        compare(t.controller.busy, false);
        verify(t.controller.errorMessage.length > 0, "the read did fail");
        dialog.close();
        tryCompare(dialog, "visible", false);
        compare(t.page.viewLabel, "Odd Side");
        compare(titles(t), "1001,1003,1005");
        verify(sidebarRow(t, "Odd Side").isCurrent);
        verify(!sidebarRow(t, "All tracks").isCurrent);

        // Not the one picked last, which a reread falls back to.
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Some") + 1, "Some", false);
        tryCompare(t.list, "count", 2);
        t.page.rescan();
        tryCompare(dialog, "opened", true, 10000);
        dialog.close();
        tryCompare(dialog, "visible", false);
        compare(t.page.shownPlaylist, "Some");
        compare(t.page.currentPlaylistLabel, "Some");
        compare(t.list.count, 2);
        verify(sidebarRow(t, "Some").isCurrent);
        compare(realAppSettings.lastPlaylistName, "", "not picked by anybody");

        // And all tracks stay all tracks.
        t.page.selectPlaylist(0, "");
        t.page.rescan();
        tryCompare(dialog, "opened", true, 10000);
        dialog.close();
        tryCompare(dialog, "visible", false);
        compare(t.page.shownPlaylist, "");
        compare(t.list.count, 6);
    }

    // A playlist renamed (staged) lists the names anew, with no read.
    function test_aStagedRenameKeepsIt() {
        const t = makePage();
        show(t, "Albums", "Odd Side");
        t.controller.setPlaylistAliases({"Some": "Renamed"});
        verify(t.controller.playlistNames.indexOf("Renamed") >= 0, "renamed");
        compare(t.page.viewLabel, "Odd Side");
        compare(t.list.count, 3);
        verify(sidebarRow(t, "Odd Side").isCurrent);
    }

    function test_theControllerWithoutATag() {
        browseFixture.holdNamesUnread(2);
        browseFixture.holdCues(6, false, true);
        const scan = createTemporaryObject(scanComponent, testCase);
        compare(scan.viewsListed([], "").length, 0, "none before a library is read");
        scan.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 10000);
        const top = scan.viewsListed([], "");
        const artists = scan.viewsListed([top[0]], "").map(key => scan.viewRow(key).name);
        compare(artists.join("|"), "Artists|Held Artist|No Artist|Albums");
        scan.showView(scan.viewsListed([top[0]], "")[2]);
        compare(scan.tracks.trackCount(), 2);
        scan.showView("no such view");
        compare(scan.tracks.trackCount(), 0);
        scan.showFolderTracks(["Held Playlist"]);
        compare(scan.tracks.trackCount(), 6);
        compare(scan.viewRow("no such view").name, undefined);
    }

    // Ten thousand artists: opened, and one picked, without a wait. Only a
    // run that is slow by itself and beside the scan's own list is a failure.
    function test_aLargeLibraryOpensAtOnce() {
        browseFixture.holdManyArtists();
        const t = makePage(20000);
        let start = Date.now();
        t.page.showView("");
        t.page.selectPlaylist(0, "");
        waitForRendering(t.page);
        const all = Math.max(1, Date.now() - start);
        const row = sidebarRow(t, "Artists");
        verify(row.count > 9000);
        start = Date.now();
        mouseClick(row, row.width * 0.5, row.height / 2);
        waitForRendering(t.page);
        const opening = Date.now() - start;
        verify(t.sidebar.count > 9000);
        start = Date.now();
        t.page.showView(t.sidebar.model[2]);
        const picking = Date.now() - start;
        compare(t.page.viewLabel, "Artist 10015");
        compare(t.list.count, 1);
        console.log("20000 tracks listed in", all, "ms; artists opened in", opening, "ms, one shown in", picking, "ms");
        verify(opening < 1000 || opening < 5 * all, "opened in " + opening + " ms");
        verify(picking < 1000 || picking < 5 * all, "shown in " + picking + " ms");
    }
}
