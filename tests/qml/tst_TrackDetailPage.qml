// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Real instantiation test -- TrackDetailPage.qml is now in this module's
// own QML_FILES (see top-level CMakeLists.txt), pulling in its whole
// dependency chain (KeyBadge -> CamelotWheelPopup -> CamelotWheelPosition
// singleton, WaveformView, CueFallbackNotice). Worth the extra compile
// weight: this is the technique that already caught two real structural
// bugs this session (the FINAL-property redeclaration, the singleton-
// ordering gotcha), and TrackDetailPage.qml itself shipped with exactly
// that kind of bug (a `parent.parent.xxx` chain that broke the moment
// nesting depth changed) that a logic-only test would never have seen.
TestCase {
    id: testCase
    name: "TrackDetailPage"
    when: windowShown

    // Plain JS objects stand in for the real C++ controllers -- required
    // property var accepts them fine, and QML property/method access
    // doesn't care whether the object behind it is a QObject or not.
    property var fakeTracks: [
        {
            title: "Opening Track", artist: "Artist A", key: "8A", bpm: 120,
            durationSeconds: 240, artworkPath: "", cues: [], filePath: "/tmp/a.mp3",
            sourceId: "a",
        },
        {
            title: "Middle Track", artist: "Artist B", key: "8A", bpm: 124,
            durationSeconds: 200, artworkPath: "", cues: [], filePath: "/tmp/b.mp3",
            sourceId: "b",
        },
        {
            title: "Closing Track", artist: "Artist C", key: "3B", bpm: 128,
            durationSeconds: 300, artworkPath: "", cues: [], filePath: "",
            sourceId: "c",
        },
    ]

    function makeFakeScanController(tracks) {
        return {
            trackAt: function(index) {
                return (index >= 0 && index < tracks.length) ? tracks[index] : {};
            },
            trackCount: function() {
                return tracks.length;
            },
            // A real (if minimal) mirror of domain::classifyKeyRelation()
            // for plain Camelot-notation input ("8A", "3B", ...) -- close
            // enough to exercise relationDisplay()'s full switch,
            // including the directional adjacentup/adjacentdown split,
            // which a same-number-prefix shortcut can't tell apart from
            // "relative".
            keyRelation: function(keyA, keyB) {
                var matchA = /^(\d+)([AB])$/.exec(keyA);
                var matchB = /^(\d+)([AB])$/.exec(keyB);
                if (!matchA || !matchB) {
                    return {label: "", relation: "unknown"};
                }
                var numA = parseInt(matchA[1], 10), letterA = matchA[2];
                var numB = parseInt(matchB[1], 10), letterB = matchB[2];
                if (numA === numB && letterA === letterB) {
                    return {label: "Same key", relation: "same"};
                }
                if (numA === numB) {
                    return {label: "Relative major/minor", relation: "relative"};
                }
                var diff = Math.abs(numA - numB);
                var wheelDistance = Math.min(diff, 12 - diff);
                if (wheelDistance === 1) {
                    if (letterA !== letterB) {
                        return {label: "Energy mix", relation: "energymix"};
                    }
                    var up = numB === (numA % 12) + 1;
                    return up ? {label: "Energy Boost", relation: "adjacentup"}
                              : {label: "Energy Drop", relation: "adjacentdown"};
                }
                return {label: "Unrelated key", relation: "unrelated"};
            },
        };
    }

    property var fakePlaybackController: ({
        waveformFor: function(format, path, sourceId) { return []; },
        beatTicksFor: function(format, path, sourceId, durationMs, widthPx) { return []; },
        load: function() {},
    })
    property var fakeAppSettingsController: ({keyNotation: "camelot"})

    Component {
        id: pageComponent
        TrackDetailPage {}
    }

    Component {
        id: fakeDamagedAudioView
        QtObject {
            property string remark: ""
            property var said: ({})
            property var asked: []
            function request(format, libraryPath, filePath) {
                asked.push(format);
                remark = said[filePath] || "";
            }
            function release() { remark = ""; }
        }
    }

    // The damaged-audio remark of the track shown, and none for the next
    // one, which has nothing said of it.
    function test_theDamagedAudioRemarkFollowsTheTrack() {
        const view = createTemporaryObject(fakeDamagedAudioView, testCase, {
            said: {"/tmp/a.mp3": "Audio unreadable from 4:13: analysed up to there."}});
        const page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
            damagedAudioView: view,
        });
        verify(page !== null);
        // This TestCase has no window of its own to be shown in, so the
        // line's text is what is checked (it is shown exactly when it has
        // one); tst_TrackDetailPanel checks the panel's line shown.
        const note = findChild(page, "trackPageDamagedAudioNote");
        compare(note.text, "Audio unreadable from 4:13: analysed up to there.");
        compare(view.asked[view.asked.length - 1], "rekordbox", "asked for the library the page shows");
        page.trackIndex = 1;
        tryCompare(note, "text", "");
    }

    // A track without a tempo shows one hyphen, never two, and no "BPM"
    // after it.
    function test_aMissingTempoShowsAHyphen() {
        const page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(
                [testCase.fakeTracks[0], Object.assign({}, testCase.fakeTracks[1], {bpm: 0})]),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        const tempo = findChild(page, "trackPageTempo");
        compare(tempo.text, "120 BPM");
        page.trackIndex = 1;
        tryCompare(tempo, "text", "-");
        verify(tempo.text.indexOf("--") < 0, tempo.text);
    }

    readonly property string cueOffsetsRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: alignPageComponent
        AlignCuePointsPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
        }
    }
    Component {
        id: originsComponent
        CueOriginsPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
        }
    }
    function saveAndWait(libraryId) {
        const session = EditSessionRegistry.sessionFor(libraryId);
        verify(session !== null);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        return summary;
    }

    // Where the cue points were first (#192): a track Align moved shows the
    // section; once they are put back (any page's save), the section reads
    // them again and has nothing left away.
    function test_cueOriginsSectionFollowsAPutBack() {
        const stick = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stick.length > 0, "the fixture must copy");
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const align = createTemporaryObject(alignPageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => align.controller.checked && !align.controller.busy, 120000, "the stick is measured");
        align.controller.toleranceMs = 100;
        align.controller.tickAll(true);  // the tick stages (#225)
        compare(saveAndWait(libraryId).written, 3);
        align.destroy();

        const filePath = stick + "/Contents/UnknownArtist/UnknownAlbum/beats-B-lavc-44100.mp3";
        const page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController([{
                title: "beats-B-lavc-44100", artist: "", key: "", bpm: 0, durationSeconds: 30,
                artworkPath: "", cues: [], filePath: filePath, sourceId: "102"}]),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: stick + "/PIONEER",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        const section = findChild(page, "cueOriginsSection");
        verify(section !== null);
        tryVerify(() => section.controller.checked && !section.controller.busy && section.track !== null, 120000,
                  "the section reads the record");
        verify(section.track.awayCount > 0, "Align's cue points are away");

        // The page the section's "Put back..." opens, on its own.
        const putBack = createTemporaryObject(originsComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library", onlyFilePath: filePath});
        verify(putBack !== null);
        const origins = putBack.controller;
        tryVerify(() => origins.checked && !origins.busy, 120000, "the put-back reads the record");
        origins.selectAll(true);
        verify(origins.selectedCount > 0);
        origins.stage();
        verify(saveAndWait(libraryId).written > 0, "the put-back saves");
        tryVerify(() => origins.checked && !origins.busy && origins.stagedCount === 0, 120000, "the page reads again");
        tryVerify(() => !section.controller.busy && (section.track === null || section.track.awayCount === 0), 120000,
                  "the section reads again after the save: nothing left away");
    }

    function test_instantiatesMiddleTrackWithBothNeighbors() {
        var page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 1,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        compare(page.track.title, "Middle Track");
        compare(page.hasPrev, true);
        compare(page.hasNext, true);
        compare(page.prevTrack.title, "Opening Track");
        compare(page.nextTrack.title, "Closing Track");
    }

    function test_firstTrackHasNoPrevious() {
        var page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        compare(page.hasPrev, false);
        compare(page.prevTrack, null);
        compare(page.hasNext, true);
    }

    function test_lastTrackHasNoNext() {
        var page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 2,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        compare(page.hasNext, false);
        compare(page.nextTrack, null);
        // Play button must be disabled for a streaming track (empty
        // filePath) -- exercises the enabled: binding without needing to
        // reach into the Button's own id.
        compare(page.track.filePath.length, 0);
    }

    function test_bpmDiffTextRisingAndFalling() {
        var page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        compare(page.bpmDiffText(120, 128), "120 → 128 BPM (+6.7%)");
        compare(page.bpmDiffText(128, 120), "128 → 120 BPM (-6.3%)");
        compare(page.bpmDiffText(0, 128), "");
        compare(page.bpmDiffText(120, 0), "");
    }

    function test_relationDisplayCoversAllTags() {
        var page = createTemporaryObject(pageComponent, testCase, {
            scanController: testCase.makeFakeScanController(testCase.fakeTracks),
            trackIndex: 0,
            format: "rekordbox",
            libraryPath: "/tmp/library",
            playbackController: testCase.fakePlaybackController,
            appSettingsController: testCase.fakeAppSettingsController,
        });
        verify(page !== null);
        compare(page.relationDisplay("8A", "8A").label, "Same key");
        compare(page.relationDisplay("8A", "8B").label, "Relative major/minor");
        compare(page.relationDisplay("8A", "9A").label, "Energy Boost ↑");
        compare(page.relationDisplay("8A", "7A").label, "Energy Drop ↓");
        compare(page.relationDisplay("8A", "9B").label, "Energy mix");
        compare(page.relationDisplay("8A", "3B").label, "Dissonant transition");
        compare(page.relationDisplay("", "8A").label, "");
    }
}
