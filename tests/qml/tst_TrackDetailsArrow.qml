// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The two ways to a track's details that say what they do (#564): the
// arrow at the end of its row, and "Track Details", the first entry of
// every menu of a track. Against the real controllers the page builds
// itself; the tracks are the fixture's, no stick is read.
TestCase {
    id: testCase
    name: "TrackDetailsArrow"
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

    property string lastPlaylistBefore: ""

    function init() {
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
        failOnWarning(/recursive rearrange/);
    }

    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        browseFixture.restore();
        // The pointer off the next page's rows.
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    function makePage() {
        browseFixture.holdCues(6, true, true);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.playlistSidebarOpen = false;
        const t = {page: page, controller: findChild(page, "scanController"), list: findChild(page, "trackListView"),
                   panel: findChild(page, "trackDetailPanel"), menu: findChild(page, "trackMenu")};
        tryCompare(t.list, "count", 6);
        tryCompare(t.controller, "busy", false);
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false);
        settle(t);
        return t;
    }

    // The pane opening or closing gives the list another width.
    function settle(t) {
        verify(waitForPolish(t.page.Window.window), "laid out");
        waitForRendering(t.page);
    }

    function trackRow(t, index) {
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out row " + index);
        return t.list.itemAtIndex(index);
    }
    function arrow(t, index) {
        const button = findChild(trackRow(t, index), "trackRowDetailsButton");
        verify(button !== null, "row " + index + " has an arrow");
        return button;
    }
    function clickArrow(t, index) {
        settle(t);
        const button = arrow(t, index);
        verify(button.visible && button.enabled && button.width > 0, "the arrow of row " + index + " can be clicked");
        mouseClick(button);
        settle(t);
    }
    // The rows whose arrow is lit, by their place in the list.
    function litRows(t) {
        const lit = [];
        for (let i = 0; i < t.list.count; ++i) {
            if (arrow(t, i).shown) {
                lit.push(i);
            }
        }
        return JSON.stringify(lit);
    }

    function test_theArrowOpensTheDetailsAndClosesThem() {
        const t = makePage();
        compare(t.page.trackPanelOpen, false);
        compare(litRows(t), "[]");
        compare(arrow(t, 1).iconName, "go-next");
        compare(arrow(t, 1).text, "Show details of \"Held Track 1001\"");
        compare(arrow(t, 1).focusPolicy, Qt.NoFocus, "no Tab stop on every row");

        clickArrow(t, 1);
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "2");
        compare(litRows(t), "[1]");
        compare(arrow(t, 1).text, "Close details of \"Held Track 1001\"");
        compare(arrow(t, 1).Accessible.checked, true);
        compare(arrow(t, 0).Accessible.checked, false);
        compare(findChild(trackRow(t, 1), "rowDetailsShownMark").visible, true);
        compare(findChild(trackRow(t, 0), "rowDetailsShownMark").visible, false);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.page).save(screenshotDir + "/browse-details-arrow.png");
        }

        clickArrow(t, 1);
        compare(t.page.trackPanelOpen, false, "the same arrow closes them");
        compare(litRows(t), "[]");
        compare(arrow(t, 1).text, "Show details of \"Held Track 1001\"");
    }

    // Also when the player goes on to the next track and takes the pane
    // with it, and when the pane is closed by its own button.
    function test_theLitArrowMovesWithTheDetails() {
        const t = makePage();
        clickArrow(t, 0);
        compare(litRows(t), "[0]");
        clickArrow(t, 3);
        compare(t.page.trackPanelOpen, true, "another row's arrow turns the pane to that row");
        compare(t.panel.trackSourceId, "4");
        compare(litRows(t), "[3]");

        const next = t.controller.tracks.trackAt(4);
        realPlayback.load(t.page.format, t.page.currentPath(), next.sourceId, next.filePath, next.title, next.artist,
                          "", []);
        compare(litRows(t), "[3]", "playing by itself turns nothing");
        // What the player sends when it moved on from the track before it.
        realPlayback.advanced("4");
        compare(t.panel.trackSourceId, "5");
        compare(litRows(t), "[4]");

        t.panel.closeRequested();
        compare(t.page.trackPanelOpen, false);
        compare(litRows(t), "[]");
    }

    // Read from the row's menu as it stands: the first entry in sight, and
    // a separator under it.
    function firstEntries(menu) {
        const seen = [];
        for (let i = 0; i < menu.count && seen.length < 2; ++i) {
            if (menu.itemAt(i).visible) {
                seen.push(menu.itemAt(i));
            }
        }
        return seen;
    }
    function openMenu(t, row) {
        t.page.openTrackMenu(row, t.page);
        tryCompare(t.menu, "opened", true);
        const first = firstEntries(t.menu);
        compare(first[0].objectName, "trackDetailsItem", "first in the menu");
        compare(first[1].objectName, "trackDetailsSeparator", "with a separator under it");
        return first[0];
    }
    function closeMenu(t) {
        t.menu.close();
        tryCompare(t.menu, "visible", false);
    }

    function test_trackDetailsIsFirstInTheRowsMenu() {
        const t = makePage();
        let item = openMenu(t, trackRow(t, 2));
        compare(item.text, "Track Details");
        compare(item.enabled, true);
        item.triggered();
        closeMenu(t);
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "3");
        settle(t);

        item = openMenu(t, trackRow(t, 0));
        compare(item.text, "Track Details", "another row's are not shown");
        closeMenu(t);

        item = openMenu(t, trackRow(t, 2));
        compare(item.text, "Close Track Details");
        item.triggered();
        closeMenu(t);
        compare(t.page.trackPanelOpen, false);
    }

    // A Matching result is a map with only some of what the pane shows,
    // and need not be in the list: the library's own row is shown.
    function test_aMatchingResultOpensTheLibrarysRow() {
        const t = makePage();
        t.controller.search("Held Track 1000");
        tryCompare(t.list, "count", 1);
        const candidate = {sourceId: "4", title: "Held Track 1003", artist: "Held Artist", key: "", bpm: 0,
                           filePath: "/nonexistent/HELD/Contents/held-1003.mp3", streamingSource: "", artworkPath: "",
                           fallbackArtworkPath: "", playlistNames: ["Held Playlist"]};
        findChild(t.page, "matchingPage").menuRequested(candidate, t.page);
        tryCompare(t.menu, "opened", true);
        const item = firstEntries(t.menu)[0];
        compare(item.objectName, "trackDetailsItem");
        compare(item.text, "Track Details");
        compare(item.enabled, true);
        item.triggered();
        closeMenu(t);
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "4");
        compare(t.panel.trackDurationMs, 203000);
        compare(t.panel.trackRating, 3);
        compare(t.panel.trackAlbum, "Odd Side");
        compare(t.panel.trackGenre, "Techno");
        compare(JSON.stringify(t.panel.trackPlaylistNames), JSON.stringify(["Held Playlist", "Held Reversed"]));
        compare(t.panel.trackCues.length, 3, "its cues too");
    }

    // A result without details to show: greyed, with the reason.
    function test_aMatchingResultWithoutDetailsSaysWhy_data() {
        return [
            {tag: "gone from the library", more: {sourceId: "999"},
             text: "Track Details (no longer in this library)"},
            {tag: "not read yet", more: {sourceId: "4", unreadable: true},
             text: "Track Details (once the stick has been read again)"},
        ];
    }
    function test_aMatchingResultWithoutDetailsSaysWhy(data) {
        const t = makePage();
        const candidate = Object.assign({title: "Held Track 1003", artist: "Held Artist", key: "", bpm: 0,
            filePath: "/nonexistent/HELD/Contents/held-1003.mp3", streamingSource: "", artworkPath: "",
            fallbackArtworkPath: "", playlistNames: []}, data.more);
        findChild(t.page, "matchingPage").menuRequested(candidate, t.page);
        tryCompare(t.menu, "opened", true);
        const item = firstEntries(t.menu)[0];
        compare(item.objectName, "trackDetailsItem");
        compare(item.enabled, false);
        compare(item.text, data.text);
        closeMenu(t);
        compare(t.page.trackPanelOpen, false);
    }
}
