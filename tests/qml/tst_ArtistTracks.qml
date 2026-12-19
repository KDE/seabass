// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The artist's other tracks in the track's details, from a real scan of a
// big library (#376): an artist of thousands of tracks used to hold the
// window for seconds each time a track was shown.
TestCase {
    id: testCase
    name: "ArtistTracks"
    width: 480
    height: 700
    visible: true
    when: windowShown

    // See browseFixture.holdManyArtists().
    readonly property int libraryTracks: 20000
    readonly property int listed: 20

    property var controller: null

    Component {
        id: controllerComponent
        ScanController {}
    }

    Component {
        id: panelComponent
        TrackDetailPanel { width: 460; height: 680 }
    }

    function scanHeld() {
        testCase.controller.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryCompare(testCase.controller, "busy", false, 60000);
        browseFixture.releaseCues();
        tryCompare(testCase.controller, "cuesPending", false, 60000);
        browseFixture.waitForScans();
    }

    function init() {
        browseFixture.holdManyArtists();
        browseFixture.holdCues(testCase.libraryTracks, false, true, "none");
        testCase.controller = createTemporaryObject(controllerComponent, testCase);
        scanHeld();
        compare(testCase.controller.totalTrackCount, testCase.libraryTracks);
    }

    function cleanup() {
        browseFixture.restore();
    }

    function makePanel() {
        const panel = createTemporaryObject(panelComponent, testCase, {
            addCueController: {statusMessage: "", errorMessage: "", busy: false, addCue: function() {}},
            playbackController: {waveformFor: function(format, path, id) { return []; },
                                 beatTicksFor: function(format, path, id, durationMs, widthPx) { return []; },
                                 cuesOnGridTimeline: (format, path, cues) => cues},
            scanController: testCase.controller,
            format: "rekordbox",
            libraryPath: "/nonexistent/HELD/PIONEER",
        });
        verify(panel !== null);
        waitForRendering(panel);
        return panel;
    }

    function trackBy(artist, sourceId) {
        return {sourceId: sourceId, title: "Shown", artist: artist, cues: [], durationSeconds: 300,
                playlistNames: [], streamingSource: ""};
    }

    function rowsOf(panel) {
        const rows = [];
        (function collect(item) {
            if (item.objectName === "artistTrackRow") {
                rows.push(item);
            }
            for (let i = 0; i < item.children.length; ++i) {
                collect(item.children[i]);
            }
        })(panel);
        return rows;
    }

    function test_aTrackIsShownAtOnce_data() {
        return [
            {tag: "an artist of 5000 tracks", artist: "Big Artist", id: "1", others: 4999, first: "Held Track 1001"},
            // By title, not as scanned: 10000 stands before 6000.
            {tag: "Various Artists", artist: "Various Artists", id: "5001", others: 4999, first: "Held Track 10000"},
            {tag: "an artist of one track", artist: "Artist 12000", id: "12001", others: 0, first: ""},
            {tag: "no artist", artist: "", id: "10011", others: 0, first: ""},
            {tag: "a blank artist", artist: "  ", id: "10011", others: 0, first: ""},
        ];
    }

    function test_aTrackIsShownAtOnce(data) {
        const panel = makePanel();
        let started = Date.now();
        testCase.controller.tracksByArtist(data.artist, data.id);
        const lookup = Date.now() - started;
        started = Date.now();
        panel.showFor(trackBy(data.artist, data.id));
        const shown = Date.now() - started;
        console.log(data.tag + ": the lookup " + lookup + " ms, the panel " + shown + " ms");
        // Before #376 a big artist held the window for about four seconds.
        // The bound sits far below that and far above a loaded test
        // machine (60 ms seen with the suites running beside it); what
        // keeps the work small is the row count checked below.
        verify(lookup < 500, "the lookup took " + lookup + " ms");
        verify(shown < 500, "the panel took " + shown + " ms");

        const rows = rowsOf(panel);
        compare(rows.length, Math.min(data.others, testCase.listed));
        const heading = findChild(panel, "artistTracksHeading");
        const more = findChild(panel, "artistTracksMore");
        compare(heading.visible, data.others > 0);
        compare(more.visible, data.others > testCase.listed);
        if (data.others > 0) {
            compare(heading.text, data.others + " more tracks by " + data.artist);
            compare(more.text, "and " + (data.others - testCase.listed) + " more");
            compare(rows[0].modelData.title, data.first);
            for (let i = 1; i < rows.length; ++i) {
                verify(rows[i - 1].modelData.title < rows[i].modelData.title, "by title");
            }
            verify(rows.every(row => row.modelData.sourceId !== data.id), "the track shown is not among them");
        }
    }

    // One artist whatever the case and the spaces around the name, but a
    // name spelled otherwise is another one.
    function test_theSameArtistIsFoundWhateverTheCase_data() {
        return [
            {tag: "case and spaces", artist: " bIG aRTIST", others: 5000},
            {tag: "sharp s", artist: "STRAUß", others: 2},
            {tag: "double s", artist: "Strauss", others: 1},
            {tag: "beyond the BMP", artist: "𐐀", others: 2},
            {tag: "part of a name", artist: "Big", others: 0},
        ];
    }

    function test_theSameArtistIsFoundWhateverTheCase(data) {
        compare(testCase.controller.tracksByArtist(data.artist, "").count, data.others);
    }

    // Nothing of the library read before is found in the next one.
    function test_anotherScanIsAnotherLibrary() {
        compare(testCase.controller.tracksByArtist("Big Artist", "1").count, 4999);
        browseFixture.holdCues(6, false, true, "none");
        scanHeld();
        compare(testCase.controller.totalTrackCount, 6);
        compare(testCase.controller.tracksByArtist("Big Artist", "1").count, 0);
        const held = testCase.controller.tracksByArtist("Held Artist", "3");
        compare(held.count, 5);
        compare(held.tracks.map(track => track.sourceId).join(","), "1,2,4,5,6");
    }
}
