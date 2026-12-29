// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// A folder of Browse's sidebar lists all the tracks under it, read only,
// once it is asked to: the controller's list and summary (against a held
// library), the page's empty state, button, badge and columns, and the
// folder's hover card.
//
// Six held tracks, "Held Track 1000" to "1005" (index 0 to 5), and a tree:
//   Sets                 (folder)
//     Sets/Peak          tracks 4, 3, 2 (in that order)
//     Sets/Warm Up       tracks 0, 1, 2
//     Sets/Deep          (folder)
//       Sets/Deep/Late   tracks 4, 5
//   Nothing              (folder, empty)
//   Held Playlist        all six, outside every folder
TestCase {
    id: testCase
    name: "FolderTracks"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    readonly property var treeNodes: [
        {path: "Sets", ownName: "Sets", depth: 0, folder: true},
        {path: "Sets/Peak", ownName: "Peak", depth: 1, folder: false},
        {path: "Sets/Warm Up", ownName: "Warm Up", depth: 1, folder: false},
        {path: "Sets/Deep", ownName: "Deep", depth: 1, folder: true},
        {path: "Sets/Deep/Late", ownName: "Late", depth: 2, folder: false},
        {path: "Nothing", ownName: "Nothing", depth: 0, folder: true}]
    readonly property string extra: "Sets/Peak@4-2|Sets/Warm Up@0-2|Sets/Deep/Late@4-5"
    readonly property var setsPlaylists: ["Sets/Peak", "Sets/Warm Up", "Sets/Deep/Late"]

    Component {
        id: scanControllerComponent
        ScanController {}
    }

    Component {
        id: pageComponent
        ScanPage {}
    }

    function makeScan() {
        browseFixture.holdCues(6, false, false, "", extra);
        browseFixture.setPlaylistNodes(treeNodes);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 10000, "the list read");
        return scan;
    }

    function rows(scan) {
        const list = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const t = scan.tracks.trackAt(i);
            list.push(t.title.replace("Held Track ", "") + " " + t.folderPlaylist);
        }
        return list;
    }

    function cleanup() {
        realAppSettings.showPlayCount = false;
        realAppSettings.showMyTags = false;
        browseFixture.releaseCues();
        browseFixture.restore();
    }

    // ---- The controller ----

    function test_theTreeIsWhatTheTestMeans() {
        const scan = makeScan();
        compare(scan.playlistTreeRows.map(r => r.path + (r.folder && !r.playlist ? "/" : "")).join(", "),
                "Sets/, Sets/Peak, Sets/Warm Up, Sets/Deep/, Sets/Deep/Late, Nothing/, Held Playlist");
    }

    // The players' order of the playlists, each in its own order, a track
    // once at its first place, named by the first playlist and the number
    // of the others.
    function test_aFolderListsItsTracksOncePlaylistByPlaylist() {
        const scan = makeScan();
        scan.showFolderTracks(setsPlaylists);
        compare(rows(scan).join(", "),
                "1004 Peak +1, 1003 Peak, 1002 Peak +1, 1000 Warm Up, 1001 Warm Up, 1005 Late");
    }

    // Nothing is listed before the folder is asked for its tracks.
    function test_aFolderWithoutAskingListsNothing() {
        const scan = makeScan();
        verify(scan.tracks.trackCount() > 0, "the library to begin with");
        scan.showFolderTracks([]);
        compare(scan.tracks.trackCount(), 0);
    }

    function test_anEmptyFolderListsNothing() {
        const scan = makeScan();
        scan.showFolderTracks([]);
        compare(scan.tracks.trackCount(), 0);
        const summary = scan.folderSummary([]);
        compare(summary.count, 0);
        compare(summary.playlistCount, 0);
        compare(summary.playlistCovers.length, 0);
    }

    function test_aPlaylistOrTheLibraryLeavesFolderMode() {
        const scan = makeScan();
        scan.showFolderTracks(setsPlaylists);
        compare(scan.tracks.trackCount(), 6);
        scan.filterByPlaylist("Sets/Warm Up");
        compare(scan.tracks.trackCount(), 3);
        compare(scan.tracks.trackAt(0).folderPlaylist, "");
        scan.showFolderTracks(setsPlaylists);
        scan.filterByPlaylist("");
        compare(scan.tracks.trackCount(), 6);
        compare(scan.tracks.trackAt(0).folderPlaylist, "");
    }

    function test_aPlaylistInsideAFolderListsItsOwnTracks() {
        const scan = makeScan();
        scan.showFolderTracks(["Sets/Warm Up"]);
        compare(rows(scan).join(", "), "1000 Warm Up, 1001 Warm Up, 1002 Warm Up");
    }

    // The summary over the unique tracks, and one mosaic per playlist.
    function test_theFolderSummaryCountsUniqueTracks() {
        const scan = makeScan();
        const summary = scan.folderSummary(setsPlaylists);
        compare(summary.count, 6, "unique tracks, not 3 + 3 + 2");
        compare(summary.playlistCount, 3);
        compare(summary.playlistCovers.map(c => c.name).join(", "), "Peak, Warm Up, Late");
        for (const cover of summary.playlistCovers) {
            compare(cover.artwork.length, 1, cover.name + ": one cover, however many tracks have it");
        }
        fuzzyCompare(summary.totalDurationSeconds, 200 + 201 + 202 + 203 + 204 + 205, 0.001);
        compare(summary.withCues + summary.withoutCues, 6);
    }

    // A renamed playlist keeps its place in the folder.
    function test_aRenamedPlaylistStaysInTheFolder() {
        const scan = makeScan();
        scan.showFolderTracks(setsPlaylists);
        scan.setPlaylistAliases({"Sets/Warm Up": "Sets/Warmer"});
        compare(scan.tracks.trackCount(), 6);
        compare(rows(scan).join(", "),
                "1004 Peak +1, 1003 Peak, 1002 Peak +1, 1000 Warmer, 1001 Warmer, 1005 Late");
    }

    // A staged folder rename renames what is inside the folder by the
    // tree, never a top-level playlist whose title starts with the
    // folder's name and a "/" (#324): "Sets/Solo" stays, and "Gigs/Solo",
    // a title of its own, is not taken back to "Sets/Solo".
    function test_aFolderRenameLeavesTitlesWithASlashAlone() {
        browseFixture.holdCues(6, false, false, "", extra + "|Sets/Solo@0-1|Gigs/Solo@3-5");
        browseFixture.setPlaylistNodes(treeNodes.concat([
            {path: "Sets/Solo", ownName: "Sets/Solo", depth: 0, folder: false},
            {path: "Gigs/Solo", ownName: "Gigs/Solo", depth: 0, folder: false}]));
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 10000, "the list read");
        scan.setPlaylistAliases({"Sets": "Gigs"});
        compare(scan.playlistNames.filter(n => n.indexOf("/") >= 0).join(", "),
                "Gigs/Peak, Gigs/Warm Up, Gigs/Deep/Late, Sets/Solo, Gigs/Solo");
        compare(scan.playlistTreeRows.filter(r => r.path === "Sets/Solo").map(r => r.name + "|" + r.parent).join(),
                "Sets/Solo|");
        scan.filterByPlaylist("Gigs/Solo");
        compare(rows(scan).join(", "), "1003 , 1004 , 1005 ", "the playlist titled Gigs/Solo");
        scan.filterByPlaylist("Sets/Solo");
        compare(rows(scan).join(", "), "1000 , 1001 ", "the playlist titled Sets/Solo");
        scan.filterByPlaylist("Gigs/Peak");
        compare(rows(scan).join(", "), "1004 , 1003 , 1002 ", "the renamed folder's playlist");
    }

    // ---- The page ----

    function makePage() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const root = stickFixture.scratchDirectory();
        verify(root.length > 0);
        browseFixture.holdCues(6, false, true, "", extra);
        browseFixture.setPlaylistNodes(treeNodes);
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: root + "/PIONEER", enginePath: root + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings,
            keepController: null});
        verify(page !== null);
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.indexOf("Sets/Peak") >= 0 && !scan.busy && !scan.cuesPending, 10000);
        return page;
    }

    function sidebarRow(page, label) {
        const list = findChild(page, "playlistList");
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            const item = list.itemAtIndex(i);
            if (item && item.label === label) {
                return item;
            }
        }
        return null;
    }

    function pickFolder(page, label) {
        const item = sidebarRow(page, label);
        verify(item !== null, label);
        mouseClick(item, item.width * 0.6, item.height / 2);
        waitForPolish(page);
    }

    function listTexts(page) {
        const list = findChild(page, "trackListView");
        const texts = [];
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            const item = list.itemAtIndex(i);
            const cell = item ? findChild(item, "rowCell_folderPlaylist") : null;
            texts.push((item ? item.title.replace("Held Track ", "") : "?") + " " + (cell ? cell.text : "-"));
        }
        return texts;
    }

    function pressShowAll(page) {
        const summary = findChild(page, "summaryPage");
        tryCompare(summary, "visible", true);
        // Laid out, so the click lands on the button.
        tryVerify(() => summary.width > 0 && summary.height > 0);
        waitForPolish(findChild(summary, "summaryPageContent"));
        const button = findChild(summary, "summaryShowTracks");
        verify(button.visible);
        mouseClick(button);
    }

    // Nothing is listed until the button is pressed: the folder's page
    // stands for the list (tst_SummaryPage has what is on it).
    function test_pageFolderShowsAButtonAndNothingElse() {
        const page = makePage();
        pickFolder(page, "Sets");
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 0);
        const summary = findChild(page, "summaryPage");
        tryCompare(summary, "visible", true);
        verify(!list.visible);
        compare(findChild(summary, "summaryShowTracks").text, "Show All Tracks Under This Folder");
        verify(!findChild(page, "folderReadOnlyBadge").visible, "no badge before there is a list");
    }

    // A folder inside a folder is read too; the Playlist column names the
    // first playlist and the number of the others.
    function test_pageButtonListsNestedFolderTracks() {
        const page = makePage();
        pickFolder(page, "Sets");
        pressShowAll(page);
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 6);
        tryCompare(findChild(page, "summaryPage"), "visible", false);
        compare(listTexts(page).join(", "),
                "1004 Peak +1, 1003 Peak, 1002 Peak +1, 1000 Warm Up, 1001 Warm Up, 1005 Late");
    }

    function test_pageInnerFolderListsOnlyItsOwnTracks() {
        const page = makePage();
        pickFolder(page, "Sets");
        if (sidebarRow(page, "Deep") === null) {
            pickFolder(page, "Sets");
        }
        pickFolder(page, "Deep");
        pressShowAll(page);
        tryCompare(findChild(page, "trackListView"), "count", 2);
        compare(listTexts(page).join(", "), "1004 Late, 1005 Late");
        compare(page.currentPlaylistLabel, "Deep");
    }

    function test_pageEmptyFolderSaysSo() {
        const page = makePage();
        pickFolder(page, "Nothing");
        // Nothing to list: the page says so, with no button to ask for it.
        const summary = findChild(page, "summaryPage");
        tryCompare(summary, "visible", true);
        verify(!findChild(summary, "summaryShowTracks").visible);
        verify(!findChild(summary, "summaryPlayAll").visible);
        const empty = findChild(summary, "summaryPageEmpty");
        verify(empty.visible);
        verify(empty.text.indexOf("No tracks under this folder") === 0, empty.text);
        compare(findChild(page, "trackListView").count, 0);
    }

    // Every header stands over its own cell, the Playlist column among them,
    // with the Plays and My Tags columns off and on.
    readonly property var columns: [
        ["headerCell_artwork", "rowCell_artwork"],
        ["sortHeader_title", "rowCell_title"],
        ["headerCell_myTags", "rowCell_myTags"],
        ["headerCell_folderPlaylist", "rowCell_folderPlaylist"],
        ["sortHeader_key", "rowCell_key"],
        ["sortHeader_bpm", "rowCell_bpm"],
        ["sortHeader_duration", "rowCell_duration"],
        ["sortHeader_cues", "cueCountLabel"],
        ["sortHeader_plays", "rowCell_plays"],
        ["headerCell_actions", "trackRowMenuButton"],
        ["headerCell_details", "trackRowDetailsButton"]]
    function test_pageHeadersStandOverTheirCells_data() {
        return [{tag: "without Plays", plays: false, myTags: false, count: 9},
                {tag: "with Plays", plays: true, myTags: false, count: 10},
                {tag: "with My Tags", plays: false, myTags: true, count: 10}];
    }
    function test_pageHeadersStandOverTheirCells(data) {
        realAppSettings.showPlayCount = data.plays;
        realAppSettings.showMyTags = data.myTags;
        if (data.myTags) {
            browseFixture.holdMyTags("read");
        }
        const page = makePage();
        page.width = data.myTags ? 1700 : 1500;
        pickFolder(page, "Sets");
        pressShowAll(page);
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 6);
        compare(page.browseTier, 2, "room for all columns");
        verify(waitForPolish(page.Window.window), "laid out");
        waitForRendering(page);
        const row = list.itemAtIndex(0);
        verify(row !== null);
        let before = -1;
        for (const column of testCase.columns) {
            const head = findChild(page, column[0]);
            const cell = findChild(row, column[1]);
            verify(cell !== null, column[1]);
            if (head === null) {
                compare(column[0], "sortHeader_plays", "only Plays can be without a header");
                compare(cell.visible, false, column[1]);
                continue;
            }
            if (column[0] === "headerCell_myTags" && !data.myTags) {
                compare(head.visible, false, column[0]);
                compare(cell.visible, false, column[1]);
                continue;
            }
            compare(head.visible, true, column[0]);
            compare(cell.visible, true, column[1]);
            const at = Math.round(head.mapToItem(page, 0, 0).x);
            compare(Math.round(cell.mapToItem(page, 0, 0).x), at, column[1] + " starts under its header");
            compare(Math.round(cell.width), Math.round(head.width), column[1] + " is as wide as its header");
            verify(at > before, column[0] + " comes after the one before");
            before = at;
        }
        // No header the list above does not know.
        const shown = Array.from(findChild(page, "headerCell_artwork").parent.children)
            .filter(item => item.visible && item.width > 0);
        compare(shown.length, data.count);
    }

    function test_pageBadgeTooltipText() {
        const page = makePage();
        pickFolder(page, "Sets");
        pressShowAll(page);
        tryCompare(findChild(page, "trackListView"), "count", 6);
        const badge = findChild(page, "folderReadOnlyBadge");
        verify(badge.visible);
        compare(findChild(badge, "folderReadOnlyBadgeText").text, "Read only");
        compare(badge.tipText, "This is a folder. It shows all tracks in its subfolders and playlists, "
                + "so the list cannot be changed here.");
    }

    // No drop (so no reorder, no add), no removal; a drag out is offered.
    function test_pageListIsReadOnlyButDraggableOut() {
        const page = makePage();
        pickFolder(page, "Sets");
        pressShowAll(page);
        tryCompare(findChild(page, "trackListView"), "count", 6);
        verify(!findChild(page, "trackDropArea").enabled, "the list takes no drop");
        compare(page.shownPlaylist, "");
        verify(!findChild(page, "trackMenu").canRemove, "nothing to remove from");
        const track = findChild(page, "scanController").folderTracks(setsPlaylists)[0];
        verify(page.trackDragCard.canDrag(track), "a drag out is offered");
        compare(page.moveSourceFor(track), "", "a copy, never a move");
    }

    function test_pageLeavingTheFolderRestoresTheList() {
        const page = makePage();
        pickFolder(page, "Sets");
        pressShowAll(page);
        tryCompare(findChild(page, "trackListView"), "count", 6);
        if (sidebarRow(page, "Peak") === null) {
            pickFolder(page, "Sets");
        }
        const item = sidebarRow(page, "Peak");
        verify(item !== null);
        mouseClick(item, item.width * 0.6, item.height / 2);
        tryCompare(findChild(page, "trackListView"), "count", 3);
        verify(!findChild(page, "folderReadOnlyBadge").visible);
        verify(findChild(page, "trackDropArea").enabled, "an ordinary playlist takes drops again");
    }

    // ---- The pop-up ----

    function test_popupShowsTheButtonThenTheReadOnlyList() {
        const page = makePage();
        const popup = page.openFolderPopup("Sets", "Sets", setsPlaylists);
        verify(popup !== null);
        verify(popup.folder);
        const state = findChild(popup, "playlistPopupFolderEmptyState");
        verify(state.visible);
        compare(popup.trackCount, 0);
        state.actionTriggered();
        tryCompare(popup, "trackCount", 6);
        verify(!state.visible);
        compare(popup.title, "Sets");
        compare(page.openFolderPopup("Sets", "Sets", setsPlaylists), popup, "the same window");
        page.closePlaylistPopups();
    }

    function test_popupMenuItemIsOnTheFolder() {
        const page = makePage();
        const item = sidebarRow(page, "Sets");
        verify(item !== null);
        item.contextRequested();
        const entry = findChild(page, "openFolderPopupItem");
        verify(entry !== null);
        entry.triggered();
        tryCompare(page, "playlistPopupCount", 1);
        page.closePlaylistPopups();
    }

    // The folder menu's delete: "Delete folder..." for one holding
    // playlists or folders (it asks), "Delete folder" for an empty one,
    // "Don't create this folder" for a new one; the question names what
    // goes, in singular and plural.
    function test_folderMenuOffersTheDeleteThatFits() {
        const page = makePage();
        const entry = findChild(page, "deleteFolderItem");
        verify(entry !== null);
        const textFor = label => {
            const item = sidebarRow(page, label);
            verify(item !== null, label);
            item.contextRequested();
            const text = entry.text;
            findChild(page, "folderMenu").close();
            return text;
        };
        compare(textFor("Sets"), "Delete folder...");
        if (sidebarRow(page, "Deep") === null) {
            pickFolder(page, "Sets");
        }
        compare(textFor("Deep"), "Delete folder...");
        compare(textFor("Nothing"), "Delete folder");
        const list = findChild(page, "playlistList");
        list.treeEdits = [{kind: "folder", name: "Fresh", parent: []}];
        tryVerify(() => list.model.indexOf("Fresh") >= 0, 2000, "Fresh is listed");
        compare(textFor("Fresh"), "Don't create this folder");

        const dialog = findChild(page, "deleteFolderDialog");
        verify(dialog !== null);
        const asked = (playlists, subfolders) => {
            dialog.folderName = "Sets";
            dialog.playlists = playlists;
            dialog.subfolders = subfolders;
            return dialog.headline;
        };
        compare(asked(4, 0), "Delete the folder \"Sets\" and its 4 playlists?");
        compare(asked(1, 0), "Delete the folder \"Sets\" and its playlist?");
        compare(asked(3, 1), "Delete the folder \"Sets\" and its 3 playlists and 1 folder?");
        compare(asked(0, 2), "Delete the folder \"Sets\" and the 2 folders inside it?");
        compare(asked(0, 1), "Delete the folder \"Sets\" and the folder inside it?");
        compare(dialog.detailText, "The tracks stay on the stick and are still listed under All tracks. "
                + "Nothing changes until you Save.");
    }

    // #405: a folder's menu renames it; the dialog starts from its own
    // name, takes no empty one, and a folder not created yet is not
    // renamed (its create is taken back instead).
    function test_folderMenuRenamesTheFolder() {
        const page = makePage();
        const entry = findChild(page, "renameFolderItem");
        verify(entry !== null, "the folder menu has Rename folder");
        const menu = findChild(page, "folderMenu");
        const dialog = findChild(page, "renameFolderDialog");
        verify(dialog !== null);
        const field = findChild(page, "renameFolderNameField");
        const opened = label => {
            const item = sidebarRow(page, label);
            verify(item !== null, label);
            item.contextRequested();
            tryCompare(menu, "opened", true);
        };
        opened("Sets");
        verify(entry.visible && entry.enabled);
        compare(entry.text, "Rename folder...");
        compare(findChild(page, "keepFolderNameItem").visible, false, "no Keep before a rename is staged");
        entry.triggered();
        menu.close();
        tryCompare(dialog, "opened", true);
        compare(JSON.stringify(dialog.titles), JSON.stringify(["Sets"]));
        compare(field.text, "Sets", "the dialog starts from the folder's own name");
        const ok = dialog.standardButton(Dialog.Ok);
        verify(ok.enabled);
        field.text = "  ";
        verify(!ok.enabled, "no empty name");
        dialog.reject();
        tryCompare(dialog, "visible", false);

        const list = findChild(page, "playlistList");
        list.treeEdits = [{kind: "folder", name: "Fresh", parent: []}];
        tryVerify(() => list.model.indexOf("Fresh") >= 0, 2000, "Fresh is listed");
        opened("Fresh");
        verify(!entry.enabled, "a folder not created yet is not renamed");
        menu.close();
    }

    // ---- The hover card ----

    function makeCard(count, covers) {
        const card = createTemporaryObject(summaryPopupComponent, testCase, {
            title: "Sets", x: 300, rowCenter: 150,
            summary: {count: count, playlistCount: covers.length, playlistCovers: covers, keys: [], bpmMin: 0,
                      bpmMax: 0, totalDurationSeconds: 600, withCues: 0, withoutCues: count, artwork: []}});
        verify(card !== null);
        card.open();
        tryCompare(card, "opened", true);
        return card;
    }

    Component {
        id: summaryPopupComponent
        PlaylistSummaryPopup {}
    }

    function cardChild(card, name) {
        return findChild(card.contentItem, name);
    }

    function covers(n) {
        const list = [];
        for (let i = 0; i < n; ++i) {
            list.push({name: "P" + i, artwork: []});
        }
        return list;
    }

    function test_cardSublabelSingularAndPlural() {
        compare(makeCard(1, covers(1)).folderSublabel, "1 track in 1 playlist");
        compare(makeCard(6, covers(3)).folderSublabel, "6 tracks in 3 playlists");
        compare(makeCard(0, covers(0)).folderSublabel, "No playlists");
    }

    function test_cardStackLayersAndBadge() {
        const three = makeCard(6, covers(3));
        verify(cardChild(three, "cardCoverRow").visible);
        compare(cardChild(three, "cardCoverRow").layers, 3);
        verify(cardChild(three, "folderBadge").visible);
        compare(cardChild(three, "summaryKicker").text, "FOLDER");
        compare(cardChild(makeCard(2, covers(2)), "cardCoverRow").layers, 2);
        compare(cardChild(makeCard(1, covers(1)), "cardCoverRow").layers, 1);
        const none = makeCard(0, covers(0));
        compare(cardChild(none, "cardCoverRow").layers, 0);
        verify(cardChild(none, "folderEmptyIcon").visible);
    }

    // The timer runs while the pointer is on the stack; each tick brings
    // the next playlist forward, and leaving puts the first back.
    function test_cardFlipAdvancesAndResets() {
        const card = makeCard(6, covers(3));
        const stack = cardChild(card, "cardCoverRow");
        const timer = cardChild(card, "coverRowTimer");
        verify(!timer.running);
        compare(timer.interval, 1300);
        compare(stack.flipIndex, 0);
        // The pointer coming on moves it at once, not at the first tick.
        stack.hovering = true;
        verify(timer.running);
        // Well under the timer's first tick, so the tick cannot pass this.
        tryCompare(stack, "flipIndex", 1, 1000);
        tryCompare(stack, "slide", 0);
        timer.triggered();
        tryCompare(stack, "flipIndex", 2);
        tryCompare(stack, "slide", 0);
        stack.advance();
        compare(stack.flipIndex, 0);
        stack.advance();
        stack.hovering = false;
        verify(!timer.running);
        compare(stack.flipIndex, 0);
    }

    function test_cardWithOneLayerDoesNotFlip() {
        const card = makeCard(2, covers(1));
        cardChild(card, "cardCoverRow").hovering = true;
        verify(!cardChild(card, "coverRowTimer").running);
    }
    // ---- Moving rows onto a folder still to be made ----

    // A point on a sidebar row, in the list's coordinates (f: 0 top, 1 bottom).
    // Every row has come to rest: the gap's shift is animated, and a point
    // on a row is read where the row is shown.
    function rowsAtRest(list) {
        for (const item of list.contentItem.children) {
            if (item.transform !== undefined && item.transform.length > 0
                    && item.transform[0].y !== list.gapShiftFor(item.y)) {
                return false;
            }
        }
        return true;
    }

    function pointOn(list, path, f) {
        const at = list.model.indexOf(path);
        verify(at >= 0, path + " is listed");
        list.positionViewAtIndex(at, ListView.Contain);
        const r = list.itemAtIndex(at);
        verify(r !== null, path + " has a row");
        return Qt.point(r.width * 0.6, r.mapToItem(list, 0, 0).y + r.height * f);
    }

    // On the page, a playlist and a folder held over a staged new folder
    // mark it as a saved folder is marked, the pointer moved there as a
    // hand moves it: in small steps, and then held still.
    function test_aRowHeldOverANewFolderOnThePageMarksIt() {
        const page = makePage();
        const list = findChild(page, "playlistList");
        verify(list.treeDragEnabled, "the page turns drag on");
        for (const [parent, fresh] of [[[], "Fresh"], [["Sets"], "Sets/Fresh"]]) {
            list.treeEdits = [{kind: "folder", name: "Fresh", parent: parent}];
            tryVerify(() => list.model.indexOf(fresh) >= 0, 2000, fresh + " is listed");
            for (const from of ["Nothing", "Held Playlist", "Sets/Peak"]) {
                if (from === "Sets/Peak" && fresh === "Sets/Fresh") {
                    continue;
                }
                const start = pointOn(list, from, 0.5);
                mousePress(list, start.x, start.y, Qt.LeftButton);
                mouseMove(list, start.x, start.y + 12, 20, Qt.LeftButton);
                tryVerify(() => list.rowDragging, 2000, from + " is dragged");
                let p = start;
                for (let i = 0; i < 60; ++i) {
                    tryVerify(() => rowsAtRest(list), 2000, "rows at rest");
                    const goal = pointOn(list, fresh, 0.5);
                    if (Math.abs(goal.y - p.y) < 2) {
                        break;
                    }
                    p = Qt.point(p.x, p.y + Math.max(-6, Math.min(6, goal.y - p.y)));
                    mouseMove(list, p.x, p.y, 15, Qt.LeftButton);
                }
                wait(400);
                const target = list.itemAtIndex(list.model.indexOf(fresh));
                verify(target.moveDropTarget, from + " held over " + fresh + " marks it (plan: "
                       + JSON.stringify(list.dropPlan) + ")");
                // Put away, not dropped: the page's controller has no stick
                // to stage on here (the list tests drop).
                list.cancelRowDrag();
                mouseRelease(list, p.x, p.y, Qt.LeftButton);
                tryVerify(() => !list.rowDragging, 2000);
            }
        }
    }
}
