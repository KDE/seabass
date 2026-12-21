// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The playlist list is in the order the players show, whatever the names
// are (#350): each library keeps its own order (rekordbox sort_order,
// OneLibrary sequenceNo, Engine's nextListId chain), and Browse lists the
// library it is on in that order, folders before what they hold. Played
// here through a real stick copy and a real ScanController, not rows set by
// the test.
TestCase {
    id: testCase
    name: "PlaylistPlayerOrder"
    when: windowShown
    width: 400
    height: 300
    visible: true

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // Made in this order, each last among its siblings; by name they would
    // be Alpha, Folder (Kid A, Kid Z), Mike, Zulu.
    readonly property var made: ["Order Zulu", "Order Mike", "Order Alpha", "Order Folder/Kid Z", "Order Folder/Kid A"]
    readonly property var inPlayerOrder: ["Order Zulu", "Order Mike", "Order Alpha", "Order Folder", "Order Folder/Kid Z", "Order Folder/Kid A"]

    Component {
        id: scanComponent
        ScanController {}
    }

    function scanned(library, stick) {
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan(library, library === "engine" ? stick + "/Engine Library" : stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, library + " scanned");
        return scan;
    }

    function ours(scan) {
        return scan.playlistTreeRows.map(r => r.path).filter(p => p.startsWith("Order "));
    }

    function test_listFollowsTheLibrary_data() {
        return [{tag: "rekordbox"}, {tag: "onelibrary"}, {tag: "engine"}];
    }
    function test_listFollowsTheLibrary(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantPlaylistsInOrder(stick, data.tag, testCase.made));
        const scan = scanned(data.tag, stick);
        compare(JSON.stringify(ours(scan)), JSON.stringify(testCase.inPlayerOrder),
                data.tag + ": the library's order, not the names'");
        const rows = scan.playlistTreeRows.filter(r => r.path.startsWith("Order "));
        compare(rows[3].folder, true, "the folder is a row");
        compare(rows[4].depth, 1, "its children below it");
    }

    // A tree that cannot be read: the list is the names the tracks carry
    // (the playlists with tracks), by name, and it says so.
    function test_aTreeThatCannotBeReadIsSaidAndTheListStillComes() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantPlaylistsInOrder(stick, "onelibrary", testCase.made));
        verify(stickFixture.breakOneLibraryPlaylistTree(stick));
        ignoreWarning(/Playlist tree not read, listing the playlists by name/);
        const scan = scanned("onelibrary", stick);
        compare(scan.playlistsUnreadable, true);
        verify(scan.playlistReadError.length > 0, "the reason is kept");
        verify(scan.playlistNames.length > 0, "the playlists the tracks name are listed");
        const names = scan.playlistTreeRows.map(r => r.path);
        const sorted = names.slice().sort();
        compare(JSON.stringify(names), JSON.stringify(sorted), "listed by name, as the fallback says");
    }

    // The queue rows a playlist window's tracks make carry the tempo and key
    // the player bar names (#391): the same ones the library row has.
    function test_aPopupQueueRowCarriesBpmAndKey() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const scan = scanned("rekordbox", stick);
        let checked = 0;
        for (const name of scan.playlistNames) {
            for (const t of scan.playlistTracks(name)) {
                const full = scan.trackBySourceId(t.sourceId);
                const row = scan.queueRowsBySourceIds([t.sourceId])[0];
                if (full.sourceId === undefined || row === undefined) {
                    continue;
                }
                compare(row.bpm, t.bpm, "bpm of " + t.sourceId);
                compare(row.key, t.key, "key of " + t.sourceId);
                if (row.bpm > 0 && row.key.length > 0) {
                    checked++;
                }
            }
            if (checked >= 3) {
                break;
            }
        }
        verify(checked >= 3, "the fixture has tracks with a tempo and a key to compare");
    }
}
