// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "NarrowWindow.js" as NarrowWindow

// TrackDetailPanel.qml headless with fake controllers: showFor() fills
// the header and playlists, the close button asks the page to close,
// and a click on the waveform opens the add-cue form. Plus the page's
// screenshot when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "TrackDetailPanel"
    width: 480
    height: 700
    visible: true
    when: windowShown

    Component {
        id: panelComponent
        TrackDetailPanel { width: 460; height: 680 }
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    function makePanel() {
        var panel = createTemporaryObject(panelComponent, testCase, {
            addCueController: {statusMessage: "", errorMessage: "", busy: false, calls: [],
                               addCue: function() { this.calls.push("addCue"); }},
            playbackController: {waveformFor: function(format, path, id) { return []; },
                                 beatTicksFor: function(format, path, id, durationMs, widthPx) { return []; },
                                 cuesOnGridTimeline: (format, path, cues) => cues},
            format: "engine",
            libraryPath: "/media/MAIN/Engine Library",
        });
        verify(panel !== null);
        waitForRendering(panel);
        return panel;
    }

    // Stands in for DamagedAudioView: what the stick's analysis ledger
    // says of each file, by its path.
    Component {
        id: fakeDamagedAudioView
        QtObject {
            property string remark: ""
            property var said: ({})
            property var asked: []
            function request(format, libraryPath, filePath) {
                asked.push(format + "|" + libraryPath + "|" + filePath);
                remark = said[filePath] || "";
            }
            function release() { remark = ""; }
        }
    }

    // What Seabass said of the track's damaged audio when it analysed it:
    // one quiet line for a damaged track, asked for the track shown;
    // nothing for an intact one or one nobody knows about.
    function test_theDamagedAudioRemarkIsShownForTheTrackItIsAbout() {
        const panel = makePanel();
        const view = createTemporaryObject(fakeDamagedAudioView, testCase, {
            said: {"/media/MAIN/Contents/damaged.flac": "Audio damaged at 1:42: the beat grid after it may be off."}});
        panel.damagedAudioView = view;
        const note = findChild(panel, "trackDamagedAudioNote");
        const damaged = makeDelegate();
        damaged.filePath = "/media/MAIN/Contents/damaged.flac";
        panel.showFor(damaged);
        compare(view.asked[view.asked.length - 1], "engine|/media/MAIN/Engine Library|/media/MAIN/Contents/damaged.flac");
        compare(note.visible, true);
        compare(note.text, "Audio damaged at 1:42: the beat grid after it may be off.");

        const intact = makeDelegate();
        intact.sourceId = "43";
        intact.filePath = "/media/MAIN/Contents/intact.flac";
        panel.showFor(intact);
        compare(note.visible, false, "nothing for an intact track");

        const unknown = makeDelegate();
        unknown.sourceId = "44";
        unknown.filePath = "";
        panel.showFor(unknown);
        compare(note.visible, false, "nothing for a track nothing is known of");
    }

    function makeDelegate() {
        return {sourceId: "42", title: "Major Tom (Reworked 2024)", artist: "DJ Amador",
                cues: [{kind: "hot", hotCueNumber: 1, positionMs: 32000, isLoop: false, loopEndMs: 0, color: "#ffcc00", comment: ""}],
                durationSeconds: 372, playlistNames: ["Peaktime", "Warm-up"], streamingSource: "",
                rating: 4, bpm: 126.5, key: "Fm", bitrate: 320, playCount: 17,
                // A real file: art the stick does not have is not shown.
                artworkPath: browseFixture.presentArtworkUrl(),
                comment: "Big room, drop at 1:04", album: "Sounds From The Deep", genre: "Techno"};
    }

    // The artist list is built from the track being SHOWN, not the one
    // that was showing before. showFor() assigns trackSourceId first, so
    // refreshing on that property's change read the previous track's
    // artist and listed the wrong artist's tracks under this one's
    // heading -- which is what it did, on real data, until this test.
    function test_artistListFollowsTheTrackBeingShown() {
        var asked = [];
        var panel = makePanel();
        panel.scanController = {
            tracksByArtist: function (artist, excludeSourceId) {
                asked.push(artist);
                return {count: 1, tracks: [{sourceId: "99", title: "Another One", durationSeconds: 300, bpm: 124, key: "8A",
                         cueCount: 0, artworkPath: "", playlistNames: []}]};
            }
        };

        var first = makeDelegate();
        panel.showFor(first);
        compare(asked[asked.length - 1], "DJ Amador");

        var second = makeDelegate();
        second.sourceId = "77";
        second.artist = "Someone Else";
        second.title = "Different Track";
        panel.showFor(second);
        compare(asked[asked.length - 1], "Someone Else");
        compare(panel.artistTracks.length, 1);
    }

    // The artist's other tracks are there to read, not to click: each
    // names its key and its length to the second, and says on hover where
    // it can be found.
    function test_artistTracksAreInformativeRows() {
        var panel = makePanel();
        panel.scanController = {
            tracksByArtist: function () {
                return {count: 1, tracks: [{sourceId: "99", title: "Another One", durationSeconds: 372, bpm: 124, key: "8A",
                         cueCount: 0, artworkPath: "", playlistNames: ["Peaktime", "Warm-up"]}]};
            }
        };
        panel.showFor(makeDelegate());
        var heading = findChild(panel, "artistTracksHeading");
        verify(heading !== null, "the list must have its subheader");
        compare(heading.text, "1 more track by " + panel.trackArtist);
        var row = findChild(panel, "artistTrackRow");
        verify(row !== null, "the artist's other track must be listed");
        compare(row.tooltipText, "In Peaktime, Warm-up");
        // The row's own popup, which the key badge's tooltip cannot take over.
        var tip = findChild(row, "artistTrackTip");
        verify(tip !== null, "the row must carry its own tooltip");
        compare(tip.text, "In Peaktime, Warm-up");
        compare(findChild(row, "artistTrackDuration").text, "6:12", "to the second, not rounded");
        verify(findChild(row, "artistTrackArtwork") !== null, "each row has room for its cover art");
        verify(row.clicked === undefined, "the row must not be a button");
    }

    // The key is a label beside the sleeve, not a row of the facts table.
    function test_keyIsBesideTheArtworkNotInTheFacts() {
        var panel = makePanel();
        panel.showFor(makeDelegate());
        var badge = findChild(panel, "trackKeyBadge");
        verify(badge !== null, "the key label must exist");
        compare(badge.visible, panel.trackKey.length > 0);
        verify(panel.trackKey.length > 0, "the test delegate must carry a key");
        var facts = findChild(panel, "trackFacts");
        verify(facts !== null);
        for (var p = badge.parent; p; p = p.parent) {
            verify(p !== facts, "the key must not sit in the facts table");
        }
        compare(badge.parent, findChild(panel, "trackArtwork").parent, "the key sits beside the artwork");
    }

    // A track without a genre shows none, and a panel that held one does
    // not keep it (#368).
    function test_aTrackWithoutAGenreClearsIt() {
        const panel = makePanel();
        panel.showFor(makeDelegate());
        compare(panel.trackGenre, "Techno");
        const bare = makeDelegate();
        bare.genre = "";
        panel.showFor(bare);
        compare(panel.trackGenre, "");
    }

    function test_showForFillsThePanel() {
        var panel = makePanel();
        panel.showFor(makeDelegate());
        compare(panel.trackTitle, "Major Tom (Reworked 2024)");
        compare(panel.trackArtist, "DJ Amador");
        compare(panel.trackDurationMs, 372000);
        compare(panel.trackPlaylistNames.length, 2);
        // The fields added for the details panel. Asserted here because
        // showFor() reads each one with a fallback, and a typo in a name
        // would silently leave the field at its "hide me" default rather
        // than failing.
        compare(panel.trackRating, 4);
        compare(panel.trackBpm, 126.5);
        compare(panel.trackKey, "Fm");
        compare(panel.trackBitrate, 320);
        compare(panel.trackPlayCount, 17);
        compare(panel.trackComment, "Big room, drop at 1:04");
        compare(panel.trackAlbum, "Sounds From The Deep");
        compare(panel.trackGenre, "Techno");
        // Passed straight through, never re-prefixed: the role already
        // hands over a file:// URL, and prefixing it again produced
        // "file://file:///..." and an image that silently did not load.
        compare(panel.trackArtworkPath, browseFixture.presentArtworkUrl());
        compare(panel.pendingPositionMs, -1);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(panel).save(screenshotDir + "/track-panel.png");
        }
    }

    // A cover the catalog names and the stick does not have: the sleeve
    // is not drawn at all (no empty frame, no broken image), as for a
    // track with no art. The rekordbox copy's art, where the row carries
    // it, is shown instead.
    function test_aMissingCoverShowsNothingOrItsFallback() {
        const panel = makePanel();
        const delegate = makeDelegate();
        delegate.artworkPath = browseFixture.missingArtworkUrl();
        panel.showFor(delegate);
        const box = findChild(panel, "trackArtwork");
        const image = findChild(panel, "trackArtworkImage");
        tryCompare(image, "sourceFailed", true);
        compare(image.showing, "");
        compare(box.visible, false, "no frame for a cover that is not there");
        waitForRendering(panel);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(panel).save(screenshotDir + "/track-panel-missing-art.png");
        }

        delegate.fallbackArtworkPath = browseFixture.presentArtworkUrl();
        panel.showFor(delegate);
        tryCompare(image, "showing", "fallback");
        compare(box.visible, true, "the fallback cover is shown in its place");
    }

    // The artist's other tracks: same rule, per row.
    function test_anArtistRowFallsBackToTheRekordboxArt() {
        const panel = makePanel();
        panel.scanController = {
            tracksByArtist: function(artist, exclude) {
                return {count: 2, tracks: [{sourceId: "7", title: "Other", durationSeconds: 300, bpm: 124, key: "8A", cueCount: 0,
                         artworkPath: browseFixture.missingArtworkUrl(),
                         fallbackArtworkPath: browseFixture.presentArtworkUrl(), playlistNames: []},
                        {sourceId: "8", title: "Neither", durationSeconds: 300, bpm: 124, key: "8A", cueCount: 0,
                         artworkPath: browseFixture.missingArtworkUrl(), playlistNames: []}]};
            }
        };
        panel.showFor(makeDelegate());
        tryVerify(() => findChild(panel, "artistTrackArtwork") !== null);
        const arts = [];
        (function collect(item) {
            if (item.objectName === "artistTrackArtwork") {
                arts.push(item);
            }
            for (let i = 0; i < item.children.length; ++i) {
                collect(item.children[i]);
            }
        })(panel);
        compare(arts.length, 2);
        const byFallback = arts[0].fallbackSource.toString().length > 0 ? arts : [arts[1], arts[0]];
        tryCompare(byFallback[0], "showing", "fallback");
        tryCompare(byFallback[1], "sourceFailed", true);
        compare(byFallback[1].showing, "");
        compare(byFallback[1].drawn, false, "nothing drawn, not a broken image");
    }

    function test_closeButtonAsksThePage() {
        var panel = makePanel();
        var spy = createTemporaryObject(spyComponent, testCase, {target: panel, signalName: "closeRequested"});
        findChild(panel, "closeTrackPanelButton").clicked();
        compare(spy.count, 1);
    }

    function test_streamingTrackHasNoAddCueHint() {
        var panel = makePanel();
        var delegate = makeDelegate();
        delegate.streamingSource = "TIDAL";
        panel.showFor(delegate);
        compare(panel.trackStreamingSource, "TIDAL");
    }

    function makeLoadedPlayer(format, sourceId, libraryPath) {
        return {waveformFor: function() { return []; }, beatTicksFor: function() { return []; },
                cuesOnGridTimeline: (format, path, cues) => cues, hasTrack: true, currentFormat: format,
                currentLibraryPath: libraryPath || "/media/MAIN/Engine Library",
                currentSourceId: sourceId, playing: true, position: 93000, duration: 372000,
                seek: function() {}, togglePlay: function() {}};
    }

    function test_thePanelKnowsWhenItsTrackIsTheLoadedOne_data() {
        return [
            {tag: "the same track", player: makeLoadedPlayer("engine", "42"), expected: true},
            {tag: "another track", player: makeLoadedPlayer("engine", "7"), expected: false},
            // rekordbox and Engine number their tracks independently.
            {tag: "the same id in the other format", player: makeLoadedPlayer("rekordbox", "42"), expected: false},
            // Nor is an id a track's name across two sticks of one format.
            {tag: "the same id on another stick", player: makeLoadedPlayer("engine", "42", "/media/OTHER/Engine Library"), expected: false},
            // Loaded as this track, its rekordbox side shown (#397).
            {tag: "the other library's side is shown", player: Object.assign(makeLoadedPlayer("rekordbox", "7", "/media/MAIN/PIONEER"),
                {loadedIdIn: (format, path) => format === "engine" && path === "/media/MAIN/Engine Library" ? "42" : ""}),
             expected: true},
            {tag: "nothing loaded", player: {waveformFor: function() { return []; }, beatTicksFor: function() { return []; },
                                             cuesOnGridTimeline: (format, path, cues) => cues},
             expected: false},
        ];
    }
    function test_thePanelKnowsWhenItsTrackIsTheLoadedOne(data) {
        var panel = makePanel();
        panel.playbackController = data.player;
        panel.showFor(makeDelegate());
        compare(panel.isLoadedTrack, data.expected);
        compare(findChild(panel, "trackRing") !== null, data.expected, "the ring exists only for the loaded track");
    }

    // This suite's platform cannot run the ring's shader. The panel must
    // then keep the sleeve where it was and open no empty row above it --
    // tests/qml-shader has the case where the ring can be drawn.
    // The loaded track gets the ring where a shader can draw it, and its
    // sleeve where one cannot. One case for both, keyed on the row's own
    // decision, so neither platform is the one nobody checks.
    function test_theLoadedTrackGetsTheRingOrItsSleeve() {
        const panel = makePanel();
        panel.playbackController = makeLoadedPlayer("engine", "42");
        panel.showFor(makeDelegate());
        compare(panel.isLoadedTrack, true);
        const row = findChild(panel, "trackRingRow");
        // The ring arrives through a Loader, so it is not there on the
        // frame the page is built: waited for rather than sampled, or
        // this reads "no shader here" on a machine that has one.
        tryVerify(function() { return findChild(panel, "trackRing") !== null || !row.showsRing; }, 2000);
        const ring = findChild(panel, "trackRing");
        const canDraw = ring !== null && ring.available;
        if (typeof shaderExpected !== "undefined" && shaderExpected) {
            verify(canDraw, "this run is on a display with a shader, so the ring must be drawable");
        }
        compare(row.showsRing, canDraw);
        // The row OPENS to the ring's size rather than appearing at it:
        // `side` is animated, and `visible` follows `side > 0`, so on
        // the first frame after showFor the row is still shut. Waited
        // for, not sampled.
        tryCompare(row, "visible", canDraw, 2000);
        tryCompare(findChild(panel, "trackArtwork"), "visible", !canDraw, 2000,
                   canDraw ? "the ring carries the cover, so the sleeve steps aside"
                           : "no ring, so the sleeve stays");
    }

    // An Engine MP3's cues are held on rekordbox's timeline (#50) and its
    // grid is Engine's: the pane draws the cues where Engine has them,
    // as the player does (51.179 ms earlier on a LAME file at 44.1 kHz),
    // so a cue on a kick sits on its beat line. A rekordbox track's cues
    // and grid are on one timeline already and stay as given.
    readonly property string lameFile: Qt.resolvedUrl("../fixtures/mp3-click/click-D-lame-44100.mp3").toString()
        .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1")
    Component {
        id: realPlayerComponent
        PlaybackController {}
    }
    Component {
        id: settingsComponent
        AppSettingsController {}
    }
    function test_anEngineMp3sCuesAreDrawnOnEnginesTimeline_data() {
        return [{tag: "engine", format: "engine", expected: 5000},
                {tag: "rekordbox", format: "rekordbox", expected: 5051.179}];
    }
    function test_anEngineMp3sCuesAreDrawnOnEnginesTimeline(data) {
        const settings = createTemporaryObject(settingsComponent, testCase);
        const was = settings.correctMp3CueTiming;
        settings.correctMp3CueTiming = true;
        // The setting is the application's: put back even when a check
        // below fails.
        try {
            const panel = makePanel();
            panel.playbackController = createTemporaryObject(realPlayerComponent, testCase);
            panel.format = data.format;
            panel.libraryPath = "/nonexistent/Library";
            const delegate = makeDelegate();
            delegate.filePath = testCase.lameFile;
            delegate.cues = [{kind: "hot", hotCueNumber: 1, positionMs: 5051.179, isLoop: false, loopEndMs: 0,
                              color: "#ffcc00", comment: ""}];
            panel.showFor(delegate);
            const view = findChild(panel, "trackDetailPanelWaveform");
            compare(view.cueData.length, 1);
            fuzzyCompare(view.cueData[0].positionMs, data.expected, 0.001);
            compare(panel.trackCues[0].positionMs, 5051.179, "the pane's own list is left as the library holds it");
        } finally {
            settings.correctMp3CueTiming = was;
        }
    }

    // #123: a click on that waveform adds a cue where the click was. The
    // pane draws an Engine MP3 on Engine's timeline and the cue writer
    // takes rekordbox's, so the click is moved by the file's lead-in
    // before it is staged: 51.179 ms on LAME, about 25 ms on FFmpeg's own
    // encoder. Staged and drawn again, the cue is back at the click. A
    // WAV, and any rekordbox track, are staged as clicked.
    function fixtureFile(name) {
        return Qt.resolvedUrl("../fixtures/" + name).toString()
            .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1");
    }
    function test_aClickOnThePaneAddsTheCueWhereItWas_data() {
        return [{tag: "engine-lame", format: "engine", file: "beat-click/beats-D-lame-44100.mp3", shift: 2257 * 1000 / 44100},
                {tag: "engine-lavc", format: "engine", file: "beat-click/beats-B-lavc-44100.mp3", shift: -1},
                {tag: "engine-wav", format: "engine", file: "mp3-lead-in/silence.wav", shift: 0},
                {tag: "rekordbox-lame", format: "rekordbox", file: "beat-click/beats-D-lame-44100.mp3", shift: 0}];
    }
    function test_aClickOnThePaneAddsTheCueWhereItWas(data) {
        const settings = createTemporaryObject(settingsComponent, testCase);
        const was = settings.correctMp3CueTiming;
        settings.correctMp3CueTiming = true;
        try {
            // Built with the recording controller and a real player, as
            // makePanel() builds its own, not swapped in afterwards.
            const panel = createTemporaryObject(panelComponent, testCase, {
                addCueController: {statusMessage: "", errorMessage: "", busy: false, calls: [],
                                   addCue: function(format, path, id, positionMs, kind, slot, color, comment,
                                                    isLoop, loopEndMs, title, file, padWasFree) {
                                       this.calls.push({positionMs: positionMs, isLoop: isLoop,
                                                        loopEndMs: loopEndMs, file: file, padWasFree: padWasFree});
                                   }},
                playbackController: createTemporaryObject(realPlayerComponent, testCase),
                format: data.format,
                libraryPath: "/nonexistent/Library",
            });
            verify(panel !== null);
            waitForRendering(panel);
            panel.addCueEnabled = true;
            const delegate = makeDelegate();
            delegate.filePath = testCase.fixtureFile(data.file);
            delegate.cues = [];
            panel.showFor(delegate);
            const view = findChild(panel, "trackDetailPanelWaveform");
            const add = findChild(panel, "addCueButton");
            verify(view !== null && add !== null);

            view.positionClicked(5000);
            compare(panel.pendingPositionMs, 5000, "the form names the position clicked");
            add.clicked();
            view.loopRangeSelected(5000, 7000);
            add.clicked();
            const staged = panel.addCueController.calls;
            compare(staged.length, 2);
            compare(staged[0].file, delegate.filePath, "with the file shown, so that Save puts it onto no other (#626)");
            verify(staged[0].padWasFree, "and that its pad was free");

            const shift = data.shift >= 0 ? data.shift : staged[0].positionMs - 5000;
            if (data.shift < 0) {
                verify(shift > 24 && shift < 27, "an FFmpeg-encoded file moves about 25 ms, not " + shift);
            }
            fuzzyCompare(staged[0].positionMs, 5000 + shift, 0.001);
            fuzzyCompare(staged[1].positionMs, 5000 + shift, 0.001);
            fuzzyCompare(staged[1].loopEndMs, 7000 + shift, 0.001);

            // Drawn on the pane as the library will hold it: at the click.
            const drawn = panel.playbackController.cuesOnGridTimeline(panel.format, panel.trackFilePath,
                [{kind: "hot", hotCueNumber: 1, positionMs: staged[0].positionMs, isLoop: false, loopEndMs: 0}]);
            fuzzyCompare(drawn[0].positionMs, 5000, 1000 / 44100);
        } finally {
            settings.correctMp3CueTiming = was;
        }
    }

    // The pane's waveform marks where the track's audio is damaged (#197):
    // the marker's time and the sentence come from the stick's ledger, as
    // the cover's patch reads them, for the track shown; a clean track
    // shows nothing.
    function test_theWaveformMarksTheDamagedTrack() {
        const stick = stickFixture.scratchDirectory();
        verify(stick.length > 0);
        verify(stickFixture.makeDirectory(stick + "/PIONEER"));
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: "Contents/a.mp3", damagedAudio: "d102000"},
            {path: "Contents/b.mp3", damagedAudio: "-"},
        ]));
        const panel = makePanel();
        panel.format = "rekordbox";
        panel.libraryPath = stick + "/PIONEER";
        const view = findChild(panel, "trackDetailPanelWaveform");
        verify(view !== null);

        const damaged = makeDelegate();
        damaged.filePath = stick + "/Contents/a.mp3";
        panel.showFor(damaged);
        tryCompare(view, "damageRemark", "Audio damaged at 1:42: the beat grid after it may be off.", 10000,
                   "the waveform's sentence for the damaged track");
        tryCompare(view, "damageAtMs", 102000, 10000, "the marker's time");
        compare(view.damageUnreadableFromMs, -1);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            waitForRendering(panel);
            grabImage(panel).save(screenshotDir + "/track-detail-panel-damage.png");
        }

        const intact = makeDelegate();
        intact.sourceId = "43";
        intact.filePath = stick + "/Contents/b.mp3";
        panel.showFor(intact);
        tryCompare(view, "damageRemark", "", 10000, "nothing for the clean track");
        compare(view.damageAtMs, -1, "no marker");
    }

    // A stand-in for the TrackEditController's staging: values by file,
    // and the revision that changes whenever one of them does.
    Component {
        id: fakeEditController
        QtObject {
            id: fake
            property int pendingRevision: 0
            property string errorMessage: ""
            property var commentLimit: ({filePath: "", known: false, reading: true, failed: false, editable: false,
                                         refusal: "", limited: false, units: 0, asciiOnly: false, reason: ""})
            // Plain data, not properties: the real controller's staged
            // values are in C++, and only pendingRevision says they changed.
            readonly property var box: ({ratings: {}, comments: {}})
            function stageRating(file, stars) {
                fake.box.ratings[file] = stars;
                fake.pendingRevision += 1;
            }
            function stageComment(file, text) {
                fake.box.comments[file] = text;
                fake.pendingRevision += 1;
            }
            function hasStagedRating(file) { return file in fake.box.ratings; }
            function stagedRating(file) { return fake.box.ratings[file]; }
            function hasStagedComment(file) { return file in fake.box.comments; }
            function stagedComment(file) { return fake.box.comments[file]; }
            function lookUpTrack() {}
            function clearError() {}
            function noteDroppedComment() {}
            function invalidate() {}
        }
    }

    // A staged rating staged again with another value is shown at once:
    // the pane read the revision only for "is there one", so a 3 staged as
    // 4 kept showing 3.
    function test_aRestagedRatingIsShown() {
        const panel = makePanel();
        const controller = createTemporaryObject(fakeEditController, testCase);
        panel.trackEditController = controller;
        const track = makeDelegate();
        track.filePath = "/media/MAIN/Contents/a.mp3";
        panel.showFor(track);
        compare(panel.shownRating, 4, "the stick's rating");
        controller.stageRating(track.filePath, 3);
        compare(panel.shownRating, 3, "staged 3");
        controller.stageRating(track.filePath, 5);
        compare(panel.shownRating, 5, "staged again as 5");
        controller.stageRating(track.filePath, 1);
        compare(panel.shownRating, 1, "and again as 1");
    }

    function test_aRestagedCommentIsShown() {
        const panel = makePanel();
        const controller = createTemporaryObject(fakeEditController, testCase);
        panel.trackEditController = controller;
        const track = makeDelegate();
        track.filePath = "/media/MAIN/Contents/a.mp3";
        panel.showFor(track);
        compare(panel.shownComment, "Big room, drop at 1:04");
        controller.stageComment(track.filePath, "first words");
        compare(panel.shownComment, "first words");
        controller.stageComment(track.filePath, "other words");
        compare(panel.shownComment, "other words", "staged again with another text");
    }

    Component {
        id: scanComponent
        ScanController {}
    }

    Component {
        id: fakeRepairerComponent
        QtObject {
            property var asked: []
            function analyseTrackAgain(rekordboxPath, enginePath, filePath) {
                asked = asked.concat([[rekordboxPath, enginePath, filePath]]);
                return true;
            }
        }
    }

    // The Damaged badge on the panel's waveform (#366) is wired to the
    // panel's repairer: it is there, asks that repairer, and shows once the
    // damaged track's check has landed. With the badge deleted from
    // TrackDetailPanel.qml this test fails on the missing badge.
    function test_theDamagedBadgeIsWiredToThePanelsRepairer() {
        const url = Qt.resolvedUrl("../fixtures/testshark_t73").toString();
        const fixtureRoot = decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.t73StickCopy(fixtureRoot, "m-after-R1b.db");
        verify(stick.length > 0, "the TESTSHARK stick must assemble");
        const pioneer = stick + "/PIONEER";
        const ids = stickFixture.rekordboxTrackIds(pioneer, 2);
        verify(ids.length === 2, "two track ids");
        // The catalog the badge's check reads, filled as a scan fills it.
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", pioneer);
        tryVerify(() => !scan.busy && !scan.cuesPending && scan.tracks.trackCount() > 0, 120000, "scanned");
        let filePath = "";
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const r = scan.tracks.trackAt(i);
            if (r.sourceId === ids[0]) {
                filePath = r.filePath;
            }
        }
        verify(filePath.length > 0, "the damaged track's row has its file");
        verify(stickFixture.damageAnalysisFile(pioneer, ids[0]), "its analysis file is damaged");

        const repairer = createTemporaryObject(fakeRepairerComponent, testCase);
        const panel = makePanel();
        panel.repairer = repairer;
        panel.format = "rekordbox";
        panel.libraryPath = pioneer;
        panel.rekordboxPath = pioneer;
        panel.enginePath = stick + "/Engine Library";
        const track = makeDelegate();
        track.filePath = filePath;
        panel.showFor(track);
        const badge = findChild(panel, "trackDetailDamagedWaveformBadge");
        verify(badge !== null, "the panel's waveform carries its Damaged badge");
        compare(badge.repairer, repairer, "wired to the panel's repairer");
        tryVerify(() => badge.visible, 60000, "the badge shows on the panel's waveform once its check lands");
        compare(badge.damageState, "damaged");
    }

    // Hot cue pads edited in the zoomed waveform (#102), as CuePadController
    // tells of them.
    Component {
        id: fakeCuePads
        QtObject {
            property int pendingRevision: 0
            property var edits: ({})
            property var notes: ({})
            property var taken: []
            function unsavedOn(file) { return edits[file] || []; }
            function leftAloneOn(file) { return notes[file] || []; }
            function withUnsaved(format, file, cues) {
                return cues.concat([{kind: "hot", hotCueNumber: 6, positionMs: 5000, isLoop: false, color: "#20c670", comment: ""}]);
            }
            function takeBackOn(file, pad) {
                taken = taken.concat([[file, pad]]);
                edits = ({});
                ++pendingRevision;
                return true;
            }
        }
    }
    function test_padsNotSavedAreListed() {
        const panel = makePanel();
        const file = "/media/MAIN/Contents/a.mp3";
        const pads = createTemporaryObject(fakeCuePads, testCase);
        panel.cuePadController = pads;
        const track = makeDelegate();
        track.filePath = file;
        panel.showFor(track);
        const list = findChild(panel, "unsavedCues");
        const waveform = findChild(panel, "trackDetailPanelWaveform");
        compare(list.visible, false);
        compare(waveform.cueData.length, 1);

        pads.edits = {[file]: [{pad: 6, change: "Hot cue 6 set at 0:05"}], "/other.mp3": [{pad: 1, change: "Another track's"}]};
        ++pads.pendingRevision;
        compare(list.visible, true);
        compare(findChild(panel, "unsavedCuesTitle").text, "Unsaved on this track");
        compare(waveform.cueData.length, 2, "the waveform shows it too");
        tryVerify(() => findChild(panel, "unsavedPad6") !== null);
        compare(findChild(panel, "unsavedPad1"), null, "only this track's");
        const row = findChild(panel, "unsavedPad6");
        compare(findChild(row, "unsavedPadText").text, "Hot cue 6 set at 0:05");
        const button = findChild(row, "unsavedPadTakeBack");
        compare(button.text, "Take Back");
        waitForPolish(testCase.Window.window);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(panel).save(screenshotDir + "/track-panel-unsaved-pads.png");
        }
        button.clicked();
        compare(pads.taken, [[file, 6]]);
        compare(list.visible, false);
        compare(waveform.cueData.length, 1);

        // What a save left alone, and why.
        pads.notes = {[file]: ["Hot cue 6 was changed on the stick meanwhile and was left alone."]};
        ++pads.pendingRevision;
        compare(list.visible, true);
        compare(findChild(panel, "unsavedCuesTitle").visible, false, "that is not unsaved");
        tryVerify(() => findChild(panel, "padLeftAlone") !== null);
        compare(findChild(panel, "padLeftAlone").text, "Hot cue 6 was changed on the stick meanwhile and was left alone.");
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // #616: adding a cue, its kind and its slot are inside the pane at the least
    // width a drag gives it, and in a larger font at its usual one.
    function test_addingACueFitsThePane_data() {
        return [{tag: "usual", width: 460, points: 0}, {tag: "least", width: 360, points: 0},
                {tag: "larger font", width: 460, points: 14}, {tag: "least, larger font", width: 360, points: 14}];
    }
    function test_addingACueFitsThePane(data) {
        const panel = makePanel();
        panel.showFor(makeDelegate());
        panel.addCueEnabled = true;
        panel.pendingPositionMs = 192000;
        NarrowWindow.show(testCase, panel, SystemFontMetrics, data);
        const cover = findChild(panel, "trackArtwork");
        compare(NarrowWindow.settledProblems(testCase, panel, ["trackFacts", "trackKeyBadge", "trackArtwork", "addCueButton"], 0), "",
                "the track");
        verify(cover.width >= 48 && cover.width === cover.height, "the cover stays square: " + cover.width + " x " + cover.height);
        if (data.tag === "usual") {
            compare(cover.width, 154);
        }
        compare(NarrowWindow.settledProblems(testCase, panel, ["addCueTitle", "addCueKind", "addCueSlot"], 0), "", "a cue");
        panel.pendingLoopEndMs = 200000;
        compare(NarrowWindow.settledProblems(testCase, panel, ["addCueTitle", "addCueSlot"], 0), "", "a loop");
    }
}
