// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The summary page of a folder or a playlist in Browse: its header and
// buttons, the row of covers with the middle track named under it, and
// the BPM, Keys and Cue points cards. First the page by itself, with a
// summary made here, then in Browse against a held library (the one
// tst_FolderTracks uses):
//   Sets                 (folder)
//     Sets/Peak          tracks 4, 3, 2 (in that order)
//     Sets/Warm Up       tracks 0, 1, 2
//     Sets/Deep          (folder)
//       Sets/Deep/Late   tracks 4, 5
//   Nothing              (folder, empty)
//   Held Playlist        all six, outside every folder
TestCase {
    id: testCase
    name: "SummaryPage"
    width: 1200
    height: 760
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

    Component {
        id: summaryPageComponent
        PlaylistSummaryPage { width: 1100; height: 700 }
    }
    Component {
        id: scanPageComponent
        ScanPage {}
    }
    Component {
        id: summaryPopupComponent
        PlaylistSummaryPopup {}
    }
    SignalSpy { id: playAllSpy; signalName: "playAllRequested" }
    SignalSpy { id: showTracksSpy; signalName: "showTracksRequested" }

    function cleanup() {
        realPlayback.stop();
        mouseMove(testCase, testCase.width - 2, testCase.height - 2);
        browseFixture.releaseCues();
        browseFixture.restore();
    }

    // ---- The page by itself ----

    // Twenty four keys, the wheel round: 4A, 6A, 1A and 8A the commonest.
    function manyKeys() {
        const keys = [];
        const top = {"4A": 57, "6A": 52, "1A": 43, "8A": 35};
        for (let n = 1; n <= 12; ++n) {
            for (const letter of ["A", "B"]) {
                const camelot = n + letter;
                keys.push({camelot: camelot, key: camelot, count: top[camelot] || 5});
            }
        }
        return keys;
    }

    function folderSummary() {
        return {
            count: 420, playlistCount: 4, playlistCovers: [], totalDurationSeconds: 140127,
            keys: manyKeys(), bpmMin: 75, bpmMax: 160,
            bpmBins: [{bpm: 74, count: 3}, {bpm: 76, count: 0}, {bpm: 138, count: 40}, {bpm: 140, count: 90},
                      {bpm: 142, count: 20}, {bpm: 160, count: 1}],
            bpmBinWidth: 2, bpmPeak: 140, withCues: 29, withoutCues: 391, artwork: []};
    }

    function tracks(n) {
        const list = [];
        for (let i = 0; i < n; ++i) {
            list.push({sourceId: String(i + 1), title: "Title " + i, artist: "Artist " + i,
                       artworkPath: "", fallbackArtworkPath: ""});
        }
        return list;
    }

    function makeSummaryPage(properties) {
        const page = createTemporaryObject(summaryPageComponent, testCase, Object.assign({
            folder: true, title: "Track IDs", summary: folderSummary(), tracks: tracks(20),
            showTracksText: "Show All Tracks Under This Folder"}, properties || {}));
        verify(page !== null);
        settle(page);
        return page;
    }

    function part(page, name) {
        const item = findChild(page, name);
        verify(item !== null, name);
        return item;
    }

    // The summary page laid out: it has its room, and what is on it
    // stands where it will be, so a click lands on what it was aimed at.
    function settle(summary) {
        tryVerify(() => summary.width > 0 && summary.height > 0);
        waitForPolish(part(summary, "summaryPageContent"));
    }

    // Where an item's top left is, in the page.
    function at(page, item) {
        return item.mapToItem(page, 0, 0);
    }

    function test_headerNamesTheFolder() {
        const page = makeSummaryPage();
        compare(part(page, "summaryPageKicker").text, "FOLDER");
        compare(part(page, "summaryPageTitle").text, "Track IDs");
        compare(part(page, "summaryPageLine").text, "420 tracks in 4 playlists, 38:55:27");
    }

    function test_headerLine_data() {
        return [
            {tag: "one of each", folder: true, count: 1, playlists: 1, seconds: 200, line: "1 track in 1 playlist, 3:20"},
            {tag: "one playlist", folder: true, count: 12, playlists: 1, seconds: 3600, line: "12 tracks in 1 playlist, 1:00:00"},
            {tag: "one track", folder: true, count: 1, playlists: 3, seconds: 59, line: "1 track in 3 playlists, 0:59"},
            {tag: "playlist", folder: false, count: 420, playlists: 0, seconds: 140127, line: "420 tracks, 38:55:27"},
            {tag: "playlist of one", folder: false, count: 1, playlists: 0, seconds: 61, line: "1 track, 1:01"},
            {tag: "no time known", folder: false, count: 3, playlists: 0, seconds: 0, line: "3 tracks"},
        ];
    }
    function test_headerLine(data) {
        const summary = Object.assign(folderSummary(), {count: data.count, playlistCount: data.playlists,
                                                         totalDurationSeconds: data.seconds});
        const page = makeSummaryPage({folder: data.folder, summary: summary});
        compare(part(page, "summaryPageKicker").text, data.folder ? "FOLDER" : "PLAYLIST");
        compare(part(page, "summaryPageLine").text, data.line);
    }

    function test_twoButtonsAndWhatTheySay() {
        const page = makeSummaryPage();
        const play = part(page, "summaryPlayAll");
        const show = part(page, "summaryShowTracks");
        verify(play.visible && show.visible);
        compare(play.text, "Play All");
        verify(play.highlighted, "Play All is the highlighted one");
        compare(show.text, "Show All Tracks Under This Folder");
        verify(!show.highlighted);
        verify(at(page, play).x < at(page, show).x, "Play All first");
        playAllSpy.target = page;
        showTracksSpy.target = page;
        playAllSpy.clear();
        showTracksSpy.clear();
        mouseClick(play);
        compare(playAllSpy.count, 1);
        compare(showTracksSpy.count, 0);
        mouseClick(show);
        compare(showTracksSpy.count, 1);
        compare(playAllSpy.count, 1);
    }

    // Header, row of covers, the middle track's name, the cards: in that
    // order down the page, and the three cards side by side, equally wide.
    function test_orderDownThePage() {
        const page = makeSummaryPage();
        const header = part(page, "summaryPageTitle");
        const row = part(page, "summaryCoverRow");
        const title = part(page, "middleTitle");
        const artist = part(page, "middleArtist");
        const bpm = part(page, "summaryBpmCard");
        const keys = part(page, "summaryKeysCard");
        const cues = part(page, "summaryCuesCard");
        for (const item of [header, row, title, artist, bpm, keys, cues]) {
            verify(item.visible, item.objectName);
        }
        verify(at(page, header).y + header.height <= at(page, row).y, "the row under the header");
        verify(at(page, row).y + row.height <= at(page, title).y, "the title under the row");
        verify(at(page, title).y + title.height <= at(page, artist).y + 1, "the artist under the title");
        verify(at(page, artist).y + artist.height <= at(page, bpm).y, "the cards under the artist");
        compare(at(page, keys).y, at(page, bpm).y);
        compare(at(page, cues).y, at(page, bpm).y);
        verify(at(page, bpm).x + bpm.width < at(page, keys).x, "BPM, then Keys");
        verify(at(page, keys).x + keys.width < at(page, cues).x, "Keys, then Cue points");
        fuzzyCompare(keys.width, bpm.width, 1);
        fuzzyCompare(cues.width, bpm.width, 1);
        // One left line: the header's texts and the first card.
        fuzzyCompare(at(page, header).x, at(page, bpm).x, 1);
        fuzzyCompare(at(page, part(page, "summaryPageKicker")).x, at(page, bpm).x, 1);
        // The name stands under the middle of the row.
        fuzzyCompare(at(page, title).x + title.width / 2, at(page, row).x + row.width / 2, 1);
        fuzzyCompare(at(page, artist).x + artist.width / 2, at(page, row).x + row.width / 2, 1);
        // Each line is as wide as the row and its text in its middle.
        compare(title.horizontalAlignment, Text.AlignHCenter);
        compare(artist.horizontalAlignment, Text.AlignHCenter);
        verify(title.contentWidth > 0 && title.contentWidth < title.width);
    }

    function test_bpmCard() {
        const page = makeSummaryPage();
        const card = part(page, "summaryBpmCard");
        compare(findChild(card, "bpmMinLabel").text, "75");
        compare(findChild(card, "bpmMaxLabel").text, "160");
        compare(findChild(card, "bpmPeakLabel").text, "Most at 140 to 141");
        const strip = findChild(card, "bpmStrip");
        verify(strip.visible && strip.width > 0);
        const min = findChild(card, "bpmMinLabel");
        const max = findChild(card, "bpmMaxLabel");
        verify(at(page, min).x < at(page, strip).x && at(page, strip).x < at(page, max).x, "the strip between its ends");
    }

    function test_keysCardNamesTheTopFourAndCountsTheRest() {
        const page = makeSummaryPage();
        const card = part(page, "summaryKeysCard");
        const pie = findChild(card, "keyPie");
        verify(pie.visible);
        compare(pie.total, 57 + 52 + 43 + 35 + 20 * 5);
        const want = [["4A", "57"], ["6A", "52"], ["1A", "43"], ["8A", "35"]];
        for (let i = 0; i < 4; ++i) {
            compare(part(card, "summaryKey" + i).text, want[i][0]);
            compare(part(card, "summaryKeyCount" + i).text, want[i][1]);
        }
        verify(findChild(card, "summaryKey4") === null, "four, no more");
        const more = part(card, "summaryKeysMore");
        verify(more.visible);
        compare(more.text, "and 20 more");
    }

    function test_keysCardRest_data() {
        return [
            {tag: "four", keys: 4, visible: false, text: ""},
            {tag: "five", keys: 5, visible: true, text: "and 1 more"},
            {tag: "two", keys: 2, visible: false, text: ""},
        ];
    }
    function test_keysCardRest(data) {
        const summary = Object.assign(folderSummary(), {keys: manyKeys().slice(0, data.keys)});
        const page = makeSummaryPage({summary: summary});
        const more = part(page, "summaryKeysMore");
        compare(more.visible, data.visible);
        if (data.visible) {
            compare(more.text, data.text);
        }
        verify(findChild(page, "summaryKey" + Math.min(4, data.keys)) === null);
    }

    function test_cuesCard() {
        const page = makeSummaryPage();
        const card = part(page, "summaryCuesCard");
        compare(part(card, "summaryCuesLine").text, "29 with, 391 without");
        compare(part(card, "summaryCuesShare").text, "7 of 100 tracks are prepared");
        const bar = part(card, "summaryCuesBar");
        const fill = part(card, "summaryCuesBarFill");
        verify(bar.width > 100);
        fuzzyCompare(fill.width / bar.width, 29 / 420, 0.01);
    }

    function test_cuesShare_data() {
        return [
            {tag: "none", withCues: 0, without: 10, share: "0 of 100 tracks are prepared"},
            {tag: "all", withCues: 10, without: 0, share: "100 of 100 tracks are prepared"},
            // One among a thousand is not "none".
            {tag: "hardly any", withCues: 1, without: 999, share: "1 of 100 tracks are prepared"},
            // And all but one is not "all".
            {tag: "nearly all", withCues: 999, without: 1, share: "99 of 100 tracks are prepared"},
        ];
    }
    function test_cuesShare(data) {
        const summary = Object.assign(folderSummary(), {count: data.withCues + data.without, withCues: data.withCues,
                                                         withoutCues: data.without});
        const page = makeSummaryPage({summary: summary});
        compare(part(page, "summaryCuesShare").text, data.share);
    }

    // The row starts with covers on both sides, names the middle track,
    // and stays where it is: nothing moves it but the user.
    function test_rowRestsOnATrackAndNamesIt() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        compare(row.count, 20);
        compare(row.currentIndex, 6);
        tryCompare(part(page, "middleTitle"), "text", "Title 6");
        compare(part(page, "middleArtist").text, "Artist 6");
        // Longer than the hover card's row takes to move on (1300 ms).
        wait(1600);
        compare(row.currentIndex, 6);
        compare(row.position, 6);
        verify(!row.moving);
    }

    function test_rowOfAFewStartsInTheirMiddle() {
        const page = makeSummaryPage({tracks: tracks(4)});
        compare(part(page, "summaryCoverRow").currentIndex, 1);
        const one = makeSummaryPage({tracks: tracks(1)});
        compare(part(one, "summaryCoverRow").currentIndex, 0);
        tryCompare(part(one, "middleTitle"), "text", "Title 0");
    }

    function test_middleTitleFollowsTheMiddleCover() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        const title = part(page, "middleTitle");
        const artist = part(page, "middleArtist");
        tryCompare(title, "text", "Title 6");
        row.slideTo(9);
        tryCompare(row, "currentIndex", 9);
        tryCompare(title, "text", "Title 9");
        compare(artist.text, "Artist 9");
        // The change is a fade, and it ends shown in full.
        tryCompare(title, "opacity", 1);
        tryCompare(artist, "opacity", 1);
        row.slideTo(0);
        tryCompare(title, "text", "Title 0");
        tryCompare(title, "opacity", 1);
    }

    // The name changes by fading out and in, not in one frame: while the
    // old name is still in full view the text is still the old one.
    function test_middleTitleChangesByFading() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        const title = part(page, "middleTitle");
        tryCompare(title, "text", "Title 6");
        tryCompare(title, "opacity", 1);
        const seen = [];
        const note = () => seen.push({text: title.text, opacity: title.opacity});
        title.opacityChanged.connect(note);
        title.textChanged.connect(note);
        row.jumpTo(7);
        tryCompare(title, "text", "Title 7");
        tryCompare(title, "opacity", 1);
        title.opacityChanged.disconnect(note);
        title.textChanged.disconnect(note);
        const change = seen.findIndex(s => s.text === "Title 7");
        verify(change > 0, "it faded before the text changed: " + JSON.stringify(seen.slice(0, 4)));
        verify(seen[change].opacity < 0.1, "the text changed out of sight, at " + seen[change].opacity);
    }

    function test_wheelMovesTheRow() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        const x = row.width / 2;
        const y = row.height / 2;
        compare(row.currentIndex, 6);
        // Down: the next one.
        mouseWheel(row, x, y, 0, -120);
        tryCompare(row, "currentIndex", 7);
        tryCompare(part(page, "middleTitle"), "text", "Title 7");
        // Up: back.
        mouseWheel(row, x, y, 0, 120);
        tryCompare(row, "currentIndex", 6);
        // Sideways, as a touchpad or a tilting wheel sends it.
        mouseWheel(row, x, y, -240, 0);
        tryCompare(row, "currentIndex", 8);
        tryCompare(row, "moving", false);
        compare(row.position, 8, "it rests on a whole cover");
    }

    function test_wheelStopsAtTheEnds() {
        const page = makeSummaryPage({tracks: tracks(4)});
        const row = part(page, "summaryCoverRow");
        const x = row.width / 2;
        const y = row.height / 2;
        for (let i = 0; i < 6; ++i) {
            mouseWheel(row, x, y, 0, 120);
        }
        tryCompare(row, "currentIndex", 0);
        tryCompare(row, "moving", false);
        compare(row.position, 0);
        for (let i = 0; i < 9; ++i) {
            mouseWheel(row, x, y, 0, -120);
        }
        tryCompare(row, "currentIndex", 3);
        tryCompare(row, "moving", false);
        compare(row.position, 3);
    }

    function test_dragMovesTheRow() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        const x = row.width / 2;
        const y = row.height / 2;
        compare(row.currentIndex, 6);
        // To the left: later tracks come to the middle.
        mouseDrag(row, x, y, -Math.round(row.nextStep * 3), 0);
        tryCompare(row, "moving", false);
        verify(row.currentIndex >= 8, "moved on by the drag, to " + row.currentIndex);
        compare(row.position, row.currentIndex, "it rests on a whole cover");
        tryCompare(part(page, "middleTitle"), "text", "Title " + row.currentIndex);
        const after = row.currentIndex;
        // And back the other way.
        mouseDrag(row, x, y, Math.round(row.nextStep * 2), 0);
        tryCompare(row, "moving", false);
        verify(row.currentIndex < after, "moved back, to " + row.currentIndex);
        compare(row.position, row.currentIndex);
    }

    function test_aCoverAtTheSideComesToTheMiddleOnAClick() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        let next = null;
        for (let i = 0; i < row.slots; ++i) {
            const slot = part(row, "summaryCover" + i);
            if (slot.place === 8) {
                next = slot;
            }
        }
        verify(next !== null && next.visible, "track 8 stands in the row");
        // Its right half: the part no nearer cover lies over.
        mouseClick(row, next.x + next.width * 0.7, row.height / 2);
        tryCompare(row, "currentIndex", 8);
    }

    function test_sidesAreSmallerDimmerAndTurnedAway() {
        const page = makeSummaryPage();
        const row = part(page, "summaryCoverRow");
        const byPlace = {};
        for (let i = 0; i < row.slots; ++i) {
            const slot = part(row, "summaryCover" + i);
            byPlace[slot.place] = slot;
        }
        const middle = byPlace[6];
        compare(middle.scale, 1);
        compare(middle.opacity, 1);
        fuzzyCompare(middle.x + middle.width / 2, row.width / 2, 1);
        for (const place of [5, 7, 4, 8]) {
            verify(byPlace[place].scale < 1, place + " is smaller");
            verify(byPlace[place].opacity < 1 && byPlace[place].opacity > 0, place + " is dimmer");
        }
        verify(byPlace[4].opacity < byPlace[5].opacity, "dimmer the further out");
        verify(byPlace[5].x < middle.x && middle.x < byPlace[7].x && byPlace[7].x < byPlace[8].x);
        verify(byPlace[5].z < middle.z && byPlace[4].z < byPlace[5].z, "the nearer one lies on top");
    }

    // An empty folder: its name, and that there is nothing; no button, no
    // row, no cards.
    function test_emptyFolderOffersNothing() {
        const page = makeSummaryPage({summary: {count: 0, playlistCount: 0, playlistCovers: [], keys: [],
                                                totalDurationSeconds: 0, withCues: 0, withoutCues: 0, artwork: []},
                                      tracks: [], showButtons: false, title: "Nothing"});
        compare(part(page, "summaryPageTitle").text, "Nothing");
        compare(part(page, "summaryPageLine").text, "No playlists");
        verify(!part(page, "summaryPlayAll").visible);
        verify(!part(page, "summaryShowTracks").visible);
        verify(!part(page, "summaryCoverRow").visible);
        verify(!part(page, "summaryBpmCard").visible);
        const empty = part(page, "summaryPageEmpty");
        verify(empty.visible);
        compare(empty.text, "No tracks under this folder.");
    }

    // ---- In Browse ----

    function makeBrowse(filesRoot) {
        realAppSettings.experimentalFeaturesEnabled = false;
        const root = stickFixture.scratchDirectory();
        verify(root.length > 0);
        browseFixture.holdCues(6, false, true, "distinct", extra, filesRoot || "");
        browseFixture.setPlaylistNodes(treeNodes);
        browseFixture.releaseCues();
        const page = createTemporaryObject(scanPageComponent, testCase, {
            width: 1200, height: 760, stickLabel: "TESTSTICK",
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
            // A fixed row ("All tracks") has a name and no label.
            if (item && (item.label === label || (item.isFixed && item.name === label))) {
                return item;
            }
        }
        return null;
    }

    function pick(page, label) {
        const item = sidebarRow(page, label);
        verify(item !== null, label);
        mouseClick(item, item.width * 0.6, item.height / 2);
        waitForPolish(page);
    }

    function test_browseFolderShowsThePage() {
        const page = makeBrowse();
        const summary = part(page, "summaryPage");
        verify(!summary.visible, "not before a folder is picked");
        verify(part(page, "trackListView").visible);
        pick(page, "Sets");
        tryCompare(summary, "visible", true);
        settle(summary);
        verify(!part(page, "trackListView").visible, "the page stands for the list");
        verify(!part(page, "folderReadOnlyBadge").visible);
        compare(part(summary, "summaryPageKicker").text, "FOLDER");
        compare(part(summary, "summaryPageTitle").text, "Sets");
        compare(part(summary, "summaryPageLine").text, "6 tracks in 3 playlists, 20:15");
        compare(part(summary, "summaryPlayAll").text, "Play All");
        compare(part(summary, "summaryShowTracks").text, "Show All Tracks Under This Folder");
        verify(part(summary, "summaryPlayAll").visible && part(summary, "summaryShowTracks").visible);
        const row = part(summary, "summaryCoverRow");
        verify(row.visible);
        compare(row.count, 6);
        // Peak's 4, 3, 2, Warm Up's 0, 1, Late's 5: the third is in the middle.
        compare(row.currentIndex, 2);
        tryCompare(part(summary, "middleTitle"), "text", "Held Track 1002");
        compare(part(summary, "middleArtist").text, "Held Artist");
        mouseWheel(row, row.width / 2, row.height / 2, 0, -120);
        tryCompare(part(summary, "middleTitle"), "text", "Held Track 1000");
        for (const name of ["summaryBpmCard", "summaryKeysCard", "summaryCuesCard"]) {
            verify(part(summary, name).visible, name);
        }
        // Tracks 1 to 4 have cue points (the held library gives track i
        // i % 5 of them).
        compare(part(summary, "summaryCuesLine").text, "4 with, 2 without");
        compare(part(summary, "summaryCuesShare").text, "67 of 100 tracks are prepared");
        // The covers are the tracks' own.
        const scan = part(page, "scanController");
        const middle = scan.folderTracks(["Sets/Peak", "Sets/Warm Up", "Sets/Deep/Late"])[2];
        compare(row.covers[2][0].source, middle.artworkPath);
        verify(middle.artworkPath.length > 0);
    }

    // Search, "Sort by" and Zoom are the list's: gone while the page
    // shows, back with the list. The rest of the bar stays.
    function test_browseToolbarFollowsThePage() {
        const page = makeBrowse();
        const tools = ["searchButton", "sortByLabel", "sortCombo", "rowSizeControl"].map(name => part(page, name));
        const sidebarButton = part(page, "playlistSidebarButton");
        for (const tool of tools) {
            verify(tool.visible, tool.objectName + " with the list");
            compare(tool.opacity, 1);
        }
        verify(sidebarButton.visible);
        // A fade, so not gone in one step: the zoom control is seen part
        // of the way out.
        const zoom = tools[3];
        const seen = [];
        const note = () => seen.push(zoom.opacity);
        zoom.opacityChanged.connect(note);
        pick(page, "Sets");
        tryCompare(part(page, "summaryPage"), "visible", true);
        settle(part(page, "summaryPage"));
        for (const tool of tools) {
            tryCompare(tool, "visible", false);
            compare(tool.opacity, 0);
        }
        zoom.opacityChanged.disconnect(note);
        verify(seen.some(o => o > 0.05 && o < 0.95), "it fades out: " + JSON.stringify(seen));
        verify(!part(page, "searchField").visible);
        verify(sidebarButton.visible, "the rest of the bar stays");
        compare(sidebarButton.opacity, 1);
        mouseClick(part(page, "summaryShowTracks"));
        tryCompare(part(page, "trackListView"), "visible", true);
        seen.length = 0;
        zoom.opacityChanged.connect(note);
        for (const tool of tools) {
            tryCompare(tool, "opacity", 1);
            verify(tool.visible, tool.objectName + " back with the list");
        }
        zoom.opacityChanged.disconnect(note);
    }

    function test_browseShowAllTracksListsTheFolder() {
        const page = makeBrowse();
        pick(page, "Sets");
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        mouseClick(part(summary, "summaryShowTracks"));
        const list = part(page, "trackListView");
        tryCompare(list, "count", 6);
        tryCompare(summary, "visible", false);
        verify(list.visible);
        verify(part(page, "folderReadOnlyBadge").visible);
        // The folder picked again: its page again.
        pick(page, "Nothing");
        pick(page, "Sets");
        tryCompare(summary, "visible", true);
        settle(summary);
    }

    function test_browseEmptyFolderHasNoButtons() {
        const page = makeBrowse();
        pick(page, "Nothing");
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        compare(part(summary, "summaryPageTitle").text, "Nothing");
        verify(!part(summary, "summaryPlayAll").visible);
        verify(!part(summary, "summaryShowTracks").visible);
        verify(!part(summary, "summaryCoverRow").visible);
        verify(part(summary, "summaryPageEmpty").visible);
    }

    // A playlist picked shows its tracks, as ever.
    function test_browsePlaylistStillShowsItsList() {
        const page = makeBrowse();
        pick(page, "Held Playlist");
        tryCompare(part(page, "trackListView"), "count", 6);
        verify(part(page, "trackListView").visible);
        verify(!part(page, "summaryPage").visible);
    }

    // The card of the sidebar row the pointer rests on, open.
    function hoverCard(page, label) {
        const item = sidebarRow(page, label);
        verify(item !== null, label);
        const list = part(page, "playlistList");
        const loader = findChild(list, "summaryLoader");
        mouseMove(item, item.width * 0.5, item.height / 2);
        mouseMove(item, item.width * 0.6, item.height / 2);
        tryVerify(() => list.summaryShown && loader.item && loader.item.opened, 3000, "the card of " + label + " opens");
        return loader.item;
    }

    // The pointer goes from the row to the card's button the way a hand
    // does, in small steps and slowly enough for the card to close if it
    // were going to: longer on the way than the list waits (summaryGrace)
    // before it closes a card the pointer has left.
    function reachCardButton(page, label, card) {
        const list = part(page, "playlistList");
        const item = sidebarRow(page, label);
        const button = findChild(card.contentItem, "summaryOpenPage");
        verify(button !== null && button.visible, "the card of " + label + " has the button");
        const from = item.mapToItem(null, item.width * 0.6, item.height / 2);
        const to = button.mapToItem(null, button.width / 2, button.height / 2);
        const steps = 24;
        for (let i = 1; i <= steps; ++i) {
            mouseMove(page.Window.contentItem, from.x + (to.x - from.x) * i / steps, from.y + (to.y - from.y) * i / steps);
            wait(25);
        }
        verify(steps * 25 > list.summaryGrace * 2, "slower than the grace");
        wait(list.summaryGrace * 2);
        verify(card.opened && list.summaryShown, "the card is still open with the pointer on its button");
        return button;
    }

    function test_browseCardButtonOpensThePlaylistPage() {
        const page = makeBrowse();
        const card = hoverCard(page, "Held Playlist");
        const button = reachCardButton(page, "Held Playlist", card);
        mouseClick(button);
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        tryCompare(card, "opened", false);
        compare(page.shownPlaylist, "Held Playlist", "the playlist is the one selected");
        compare(part(summary, "summaryPageKicker").text, "PLAYLIST");
        compare(part(summary, "summaryPageTitle").text, "Held Playlist");
        compare(part(summary, "summaryPageLine").text, "6 tracks, 20:15");
        const show = part(summary, "summaryShowTracks");
        compare(show.text, "Show Tracks");
        compare(part(summary, "summaryCoverRow").count, 6);
        tryCompare(part(summary, "middleTitle"), "text", "Held Track 1002");
        verify(!part(page, "trackListView").visible);
        // Show Tracks: its list, as picking it shows it.
        mouseClick(show);
        tryCompare(summary, "visible", false);
        const list = part(page, "trackListView");
        verify(list.visible);
        tryCompare(list, "count", 6);
        compare(page.shownPlaylist, "Held Playlist");
        // Picked in the sidebar afterwards it shows its list, not the page.
        pick(page, "Sets");
        tryCompare(summary, "visible", true);
        settle(summary);
        mouseMove(testCase, testCase.width - 2, testCase.height - 2);
        pick(page, "Held Playlist");
        tryCompare(summary, "visible", false);
        tryCompare(list, "count", 6);
    }

    function test_browseCardButtonOpensTheFolderPage() {
        const page = makeBrowse();
        pick(page, "Held Playlist");
        tryCompare(part(page, "trackListView"), "count", 6);
        const card = hoverCard(page, "Sets");
        const button = reachCardButton(page, "Sets", card);
        mouseClick(button);
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        compare(part(summary, "summaryPageKicker").text, "FOLDER");
        compare(part(summary, "summaryPageTitle").text, "Sets");
        compare(page.shownFolder, "Sets");
    }

    // "All tracks" is no playlist: its card has no way to a page.
    function test_browseCardOfAllTracksHasNoButton() {
        const page = makeBrowse();
        const card = hoverCard(page, "All tracks");
        const button = findChild(card.contentItem, "summaryOpenPage");
        verify(button !== null);
        verify(!button.visible);
    }

    // Play All: the folder's tracks in its playlists' order, from the
    // first, each one once. The files are there (empty, which is all the
    // queue asks: see tst_PlaybackQueue), so the player takes them.
    function test_browsePlayAllStartsTheFirstAndMovesOn() {
        const files = stickFixture.scratchDirectory();
        verify(files.length > 0);
        for (let i = 0; i < 6; ++i) {
            verify(stickFixture.touchNew(files + "/held-" + (1000 + i) + ".mp3"));
        }
        const page = makeBrowse(files);
        pick(page, "Sets");
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        verify(!realPlayback.hasTrack);
        mouseClick(part(summary, "summaryPlayAll"));
        // Peak's first track is track 4, "Held Track 1004", row id 5.
        tryCompare(realPlayback, "currentSourceId", "5");
        compare(realPlayback.title, "Held Track 1004");
        verify(summary.visible, "the page stays");
        // What the end of a track does: on to the next, in the folder's
        // order (ids 5, 4, 3, 1, 2, 6).
        const order = ["4", "3", "1", "2", "6"];
        for (const id of order) {
            verify(realPlayback.hasNext, "a next one before " + id);
            realPlayback.next();
            compare(realPlayback.currentSourceId, id);
        }
        verify(!realPlayback.hasNext, "the last one ends it");
    }

    // On a playlist's page, in the playlist's own order whatever the list
    // was sorted by.
    function test_browsePlayAllOfAPlaylistUsesItsOwnOrder() {
        const files = stickFixture.scratchDirectory();
        for (let i = 0; i < 6; ++i) {
            verify(stickFixture.touchNew(files + "/held-" + (1000 + i) + ".mp3"));
        }
        const page = makeBrowse(files);
        // Peak is inside Sets: opened if it is shut.
        if (sidebarRow(page, "Peak") === null) {
            pick(page, "Sets");
        }
        pick(page, "Peak");
        tryCompare(part(page, "trackListView"), "count", 3);
        page.sortByColumn("title");
        const scan = part(page, "scanController");
        tryVerify(() => scan.tracks.trackAt(0).title === "Held Track 1002");
        // The click sent Peak's card away until the pointer has been on
        // another row.
        const other = sidebarRow(page, "Warm Up");
        mouseMove(other, other.width * 0.6, other.height / 2);
        const card = hoverCard(page, "Peak");
        mouseClick(reachCardButton(page, "Peak", card));
        const summary = part(page, "summaryPage");
        tryCompare(summary, "visible", true);
        settle(summary);
        mouseClick(part(summary, "summaryPlayAll"));
        tryCompare(realPlayback, "currentSourceId", "5");
        realPlayback.next();
        compare(realPlayback.currentSourceId, "4");
        realPlayback.next();
        compare(realPlayback.currentSourceId, "3");
        verify(!realPlayback.hasNext);
    }

    // ---- The hover card ----

    function makeCard(summary) {
        const card = createTemporaryObject(summaryPopupComponent, testCase, {
            title: "Peak Time", x: 300, rowCenter: 150, summary: summary});
        verify(card !== null);
        card.open();
        tryCompare(card, "opened", true);
        return card;
    }

    function playlistSummary(covers) {
        const artwork = [];
        for (let i = 0; i < covers; ++i) {
            artwork.push({source: browseFixture.colouredArtworkUrl(browseFixture.distinctArtworkColour(i)),
                          fallbackSource: ""});
        }
        return {count: 12, keys: [], bpmMin: 0, bpmMax: 0, totalDurationSeconds: 600, withCues: 0,
                withoutCues: 12, artwork: artwork};
    }

    // A playlist's card has the row of covers a folder's has: its tracks'
    // covers, one in the middle and one on each side, moving while the
    // pointer is on it.
    function test_playlistCardHasTheRowOfCovers() {
        const card = makeCard(playlistSummary(4));
        verify(!card.folder);
        const covers = findChild(card.contentItem, "cardCoverRow");
        verify(covers !== null && covers.visible);
        compare(covers.covers.length, 4);
        compare(covers.layers, 3);
        verify(!findChild(card.contentItem, "folderBadge").visible, "no folder mark on a playlist");
        const row = findChild(card.contentItem, "cardCovers");
        compare(row.count, 4);
        compare(row.currentIndex, 0);
        // Each place is one track's cover, not a mosaic of four.
        compare(row.covers[1].length, 1);
        compare(row.covers[1][0].source, playlistSummary(4).artwork[1].source);
        let shown = 0;
        for (let i = 0; i < row.slots; ++i) {
            const slot = findChild(row, "cardCover" + i);
            verify(slot !== null);
            if (slot.visible && slot.opacity > 0) {
                ++shown;
            }
        }
        compare(shown, 3, "the middle one and one on each side");
        const timer = findChild(card.contentItem, "coverRowTimer");
        verify(!timer.running);
        covers.hovering = true;
        verify(timer.running);
        // At once, well before the timer's first tick (1300 ms).
        tryCompare(covers, "flipIndex", 1, 1000);
        tryCompare(row, "currentIndex", 1);
        timer.triggered();
        tryCompare(covers, "flipIndex", 2);
        covers.hovering = false;
        compare(covers.flipIndex, 0);
        verify(!timer.running);
    }

    function test_playlistCardWithOneCoverOrNoneStandsStill() {
        const one = makeCard(playlistSummary(1));
        const covers = findChild(one.contentItem, "cardCoverRow");
        compare(covers.layers, 1);
        covers.hovering = true;
        verify(!findChild(one.contentItem, "coverRowTimer").running);
        const none = makeCard(playlistSummary(0));
        const bare = findChild(none.contentItem, "cardCoverRow");
        compare(bare.layers, 1, "one neutral tile");
        verify(findChild(findChild(none.contentItem, "cardCover0"), "neutralCover").visible);
        verify(!findChild(none.contentItem, "folderEmptyIcon").visible, "that is the empty folder's");
    }

    // The card says whether it leads to a page.
    function test_cardButtonOnlyWhenAPageIsOffered() {
        const card = makeCard(playlistSummary(2));
        const button = findChild(card.contentItem, "summaryOpenPage");
        verify(button !== null);
        verify(!button.visible);
        card.pageOffered = true;
        verify(button.visible);
        compare(button.text, "Open Summary Page");
        const spy = createTemporaryObject(spyComponent, testCase, {target: card, signalName: "pageRequested"});
        mouseClick(button);
        compare(spy.count, 1);
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }
}
