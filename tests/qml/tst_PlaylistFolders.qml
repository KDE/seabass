// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse's playlist sidebar with folders: the order the controller
// publishes, the indent and chevron, a click on a folder, the Engine
// folder that is a playlist too, the filter through closed folders, the
// folder over the playlist shown, drops and menus, and the flat list the
// "This Playlist" popup shares the row with. Against a stand-in controller.
TestCase {
    id: testCase
    name: "PlaylistFolders"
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

    Component {
        id: fakeScanComponent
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

    Component {
        id: listComponent
        PlaylistListView {
            width: 300
            height: 400
            trackDropsEnabled: true
            fileDropsEnabled: true
            property var picked: []
            property var menus: []
            onPlaylistPicked: (index, name) => picked = picked.concat([index + ":" + name])
            onPlaylistContextRequested: (name, row) => menus = menus.concat([name])
        }
    }

    function makeList(props) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, props || {});
        const list = createTemporaryObject(listComponent, testCase, {scanController: fake});
        verify(list !== null);
        waitForRendering(list);
        return {list: list, fake: fake};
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

    function clickRow(list, name) {
        const r = row(list, name);
        mouseClick(r, r.width * 0.6, r.height / 2);
    }

    function test_followsThePublishedOrderWithFoldersAsRows() {
        const m = makeList();
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        compare(row(m.list, "Sets").label, "Sets");
        verify(row(m.list, "Sets").isFolder);
        verify(row(m.list, "Empty").isFolder);
        verify(!row(m.list, "Solo").isFolder);
    }

    function test_childrenShowOwnNameIndented() {
        const m = makeList();
        const warmup = row(m.list, "Sets/Warmup");
        compare(warmup.label, "Warmup");
        compare(warmup.depth, 1);
        compare(row(m.list, "Sets").depth, 0);
        compare(row(m.list, "Solo").depth, 0);
        // Indented by depth: a child's name stands to the right of its folder's.
        const a = row(m.list, "Sets").mapToItem(null, 0, 0).x;
        verify(warmup.depth > 0 && warmup.mapToItem(null, 0, 0).x >= a);
    }

    function test_chevronShowsOpenOrClosed() {
        const m = makeList();
        verify(row(m.list, "Sets").expanded);
        verify(findChild(row(m.list, "Sets"), "playlistRowChevron").visible);
        // It stands at the right end of the row, after the name, and a
        // playlist keeps no room for one: no column before the names.
        const sets = row(m.list, "Sets");
        const chevron = findChild(sets, "playlistRowChevron");
        const name = findChild(sets, "playlistRowName");
        verify(chevron.mapToItem(sets, 0, 0).x >= name.mapToItem(sets, 0, 0).x + name.width,
               "the chevron is right of the name");
        verify(chevron.mapToItem(sets, 0, 0).x + chevron.width > sets.width * 0.8,
               "and at the right end of the row");
        const solo = row(m.list, "Solo");
        verify(!findChild(solo, "playlistRowChevron").visible);
        compare(findChild(solo, "playlistRowChevron").active, false);
        compare(findChild(solo, "playlistRowName").mapToItem(solo, 0, 0).x,
                findChild(sets, "playlistRowName").mapToItem(sets, 0, 0).x,
                "top-level names share one left line");
        m.fake.collapsedPlaylistFolders = ["Sets"];
        verify(!row(m.list, "Sets").expanded);
    }

    function test_clickOnAFolderRowTogglesOnly() {
        const m = makeList();
        clickRow(m.list, "Sets");
        compare(names(m.list), "All tracks|Sets|Solo|Crate|Crate/Inner|Empty");
        compare(m.list.picked.length, 0);
        compare(m.fake.toggled.join(), "Sets:closed");
        clickRow(m.list, "Sets");
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Crate/Inner|Empty");
        compare(m.list.picked.length, 0);
    }

    function test_emptyFolderIsShownAndToggles() {
        const m = makeList();
        clickRow(m.list, "Empty");
        compare(m.fake.toggled.join(), "Empty:closed");
        compare(m.list.picked.length, 0);
    }

    function test_engineFolderWithTracksSelectsAndChevronToggles() {
        const m = makeList();
        const crate = row(m.list, "Crate");
        clickRow(m.list, "Crate");
        compare(m.list.picked.join(), "4:Crate");
        compare(m.fake.toggled.length, 0);
        const chev = findChild(crate, "playlistRowChevronArea");
        verify(chev !== null);
        mouseClick(chev, chev.width / 2, chev.height / 2);
        compare(m.fake.toggled.join(), "Crate:closed");
        compare(m.list.picked.length, 1);
        compare(names(m.list), "All tracks|Sets|Sets/Warmup|Sets/Peak|Solo|Crate|Empty");
    }

    function test_filterSearchesClosedFoldersAndKeepsTheStoredState() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        compare(names(m.list), "All tracks|Sets|Solo|Crate|Crate/Inner|Empty");
        m.list.searchQuery = "warm";
        compare(names(m.list), "All tracks|Sets|Sets/Warmup");
        verify(row(m.list, "Sets").expanded);
        // A folder is no toggle while the filter holds it open.
        clickRow(m.list, "Sets");
        compare(m.fake.toggled.length, 0);
        compare(m.fake.collapsedPlaylistFolders.join(), "Sets");
        m.list.searchQuery = "";
        compare(names(m.list), "All tracks|Sets|Solo|Crate|Crate/Inner|Empty");
        verify(!row(m.list, "Sets").expanded);
    }

    function test_filterHidesFoldersWithoutAMatch() {
        const m = makeList();
        m.list.searchQuery = "solo";
        compare(names(m.list), "All tracks|Solo");
        m.list.searchQuery = "nothing here";
        compare(names(m.list), "All tracks");
    }

    function test_collapsingTheFolderOfTheShownPlaylistKeepsItAndMarksTheFolder() {
        const m = makeList();
        m.list.shownPlaylist = "Sets/Peak";
        clickRow(m.list, "Sets");
        compare(m.list.shownPlaylist, "Sets/Peak");
        compare(m.list.picked.length, 0);
        const sets = row(m.list, "Sets");
        verify(!sets.expanded);
        verify(sets.quietCurrent);
        verify(!sets.isCurrent);
        m.list.shownPlaylist = "Solo";
        verify(!row(m.list, "Sets").quietCurrent);
    }

    function test_showingAPlaylistInAClosedFolderOpensAndRemembersIt() {
        const m = makeList();
        m.fake.collapsedPlaylistFolders = ["Sets"];
        m.list.shownPlaylist = "Sets/Warmup";
        compare(m.fake.collapsedPlaylistFolders.length, 0);
        verify(m.list.model.indexOf("Sets/Warmup") >= 0);
        verify(row(m.list, "Sets/Warmup").isCurrent);
    }

    function test_aFolderClosedOverTheShownPlaylistStaysClosedAfterARescan() {
        const m = makeList();
        m.list.shownPlaylist = "Sets/Peak";
        clickRow(m.list, "Sets");
        m.fake.playlistTreeRows = testCase.sampleRows.slice();
        compare(m.fake.collapsedPlaylistFolders.join(), "Sets");
        verify(!row(m.list, "Sets").expanded);
    }

    function test_folderRowsTakeNoDropsNoMenuNoCountAndPlaylistRowsKeepTheirs() {
        const m = makeList();
        const sets = row(m.list, "Sets");
        verify(!sets.acceptsTrackDrop);
        verify(!sets.acceptsFileDrop);
        verify(!sets.hasPlaylist);
        compare(sets.count, 0);
        verify(!sets.showsCount);
        sets.contextRequested();
        compare(m.list.menus.length, 0);
        const warmup = row(m.list, "Sets/Warmup");
        verify(warmup.acceptsTrackDrop);
        verify(warmup.acceptsFileDrop);
        compare(warmup.count, 3);
        warmup.contextRequested();
        compare(m.list.menus.join(), "Sets/Warmup");
        // An Engine folder that is a playlist takes drops like one.
        verify(row(m.list, "Crate").acceptsTrackDrop);
        compare(row(m.list, "Crate").count, 2);
    }

    function test_pickedIndexIsThePlaylistsPlaceAmongThePlaylists() {
        const m = makeList();
        clickRow(m.list, "Solo");
        compare(m.list.picked.join(), "3:Solo");
        clickRow(m.list, "Crate/Inner");
        compare(m.list.picked.join(), "3:Solo,5:Crate/Inner");
    }

    function test_aFlatControllerGivesAFlatList() {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {playlistTreeRows: [], playlistNames: ["A", "B/C"]});
        const list = createTemporaryObject(listComponent, testCase, {scanController: fake});
        waitForRendering(list);
        compare(names(list), "All tracks|A|B/C");
        compare(row(list, "B/C").label, "B/C");
        compare(row(list, "B/C").depth, 0);
        verify(!row(list, "A").isFolder);
    }

    Component {
        id: bareRowComponent
        PlaylistRowDelegate { index: 0; width: 200; name: "A / B" }
    }

    function test_theRowKeepsItsFlatLookWithoutTheNewProperties() {
        const r = createTemporaryObject(bareRowComponent, testCase);
        verify(r !== null);
        compare(r.depth, 0);
        compare(r.label, "");
        verify(!r.isFolder);
        verify(r.showsCount);
        verify(!r.quietCurrent);
        verify(!findChild(r, "playlistRowChevron").visible);
    }
}
