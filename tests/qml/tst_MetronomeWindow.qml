// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The metronome window (`seabass --metronome`): what it says before a
// file is dropped on it, and what it says of a file it cannot read.
TestCase {
    id: testCase
    name: "MetronomeWindow"
    width: 200
    height: 200
    visible: true
    when: windowShown

    Component {
        id: windowComponent
        MetronomeWindow {}
    }

    // A path as a file: address, on Windows too ("file://" + "C:/..."
    // would name a computer called c).
    function fileUrl(path) {
        return path.startsWith("/") ? "file://" + path : "file:///" + path;
    }

    // Put back here, so that a check that fails leaves it as it was too.
    property var staticGridsBefore: undefined
    property var wholeBpmBefore: undefined

    function init() {
        staticGridsBefore = controllerFixture.storeRawSetting("music/analysisStaticGridsOnly", undefined);
        wholeBpmBefore = controllerFixture.storeRawSetting("music/analysisPreferWholeBpm", undefined);
    }

    function cleanup() {
        controllerFixture.storeRawSetting("music/analysisStaticGridsOnly", staticGridsBefore);
        controllerFixture.storeRawSetting("music/analysisPreferWholeBpm", wholeBpmBefore);
    }

    function test_itAsksForAFileAndShowsNoControlsWithoutOne() {
        const metronome = createTemporaryObject(windowComponent, testCase);
        verify(metronome !== null, "the window must instantiate");
        tryCompare(metronome, "visible", true);
        compare(findChild(metronome, "metronomeTitle").text, "Drop a music file on me");
        compare(findChild(metronome, "metronomeSummary").text, "I jump on every beat Seabass finds");
        // Nothing to play, so nothing to play it with: the strips and
        // the buttons come with a track.
        compare(findChild(metronome, "metronomeLower").visible, false);
        compare(findChild(metronome, "metronomeTiming").visible, false);
        const track = findChild(metronome, "metronomeTrack");
        compare(track.beatCount, 0);
        compare(track.phaseAt(1000), -1);
        compare(track.levels(0, 1000, 4).length, 4);
        compare(track.soundSilenced, true, "what a test plays is not heard");
    }

    function test_aFileThatIsNoMusicIsSaidSoAndTheRobotStays() {
        const metronome = createTemporaryObject(windowComponent, testCase, {
            // This test's own source: a file that is there and is no audio.
            firstFile: Qt.resolvedUrl("tst_MetronomeWindow.qml")
        });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        // Named at once, while it is listened to.
        compare(track.title, "tst_MetronomeWindow");
        tryCompare(track, "busy", false, 30000);
        // This error and no other: "no decoder on this computer" would
        // be a lane that tests nothing here.
        compare(track.error, "This file could not be decoded");
        compare(findChild(metronome, "metronomeSummary").text, track.error);
        compare(track.beatCount, 0);
        compare(findChild(metronome, "metronomeLower").visible, false);
        verify(findChild(metronome, "metronomeRobot") !== null);
    }

    // A web link dropped on the window is no file Seabass can read: it
    // is said so, not met with silence.
    function test_aLinkThatIsNoLocalFileIsSaidSo() {
        const metronome = createTemporaryObject(windowComponent, testCase);
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        track.load("https://example.org/song.mp3");
        compare(track.busy, false);
        compare(track.error, "Only a file on this computer can be played");
        compare(findChild(metronome, "metronomeSummary").text, track.error);
        compare(track.beatCount, 0);
    }

    // The link takes nothing away: the file that was loaded keeps its
    // beats, and the next file that can be read takes the words away.
    function test_aLinkLeavesTheLoadedFileAndTheNextFileClearsItsError() {
        const file = stickFixture.scratchDirectory() + "/metronome/kept under a link.wav";
        verify(artworkFixture.writeBeatWav(file, 24, 120));
        const metronome = createTemporaryObject(windowComponent, testCase, { firstFile: fileUrl(file) });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "");
        const beats = track.beatCount;
        verify(beats >= 44, "beats: " + beats);
        track.load("https://example.org/song.mp3");
        compare(track.error, "Only a file on this computer can be played");
        compare(track.busy, false);
        compare(track.beatCount, beats);
        compare(track.title, "kept under a link");
        track.load(fileUrl(file));
        compare(track.error, "");
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "");
        compare(track.beatCount, beats);
    }

    // What Preferences says about the grid reaches the metronome: a track
    // that goes from 120 to 126 BPM halfway is followed, and gets one
    // tempo with only static grids.
    function test_onlyStaticGridsHoldsHereToo() {
        const file = stickFixture.scratchDirectory() + "/metronome/another tempo halfway.wav";
        verify(artworkFixture.writeBeatWav(file, 90, 120, 126));
        const metronome = createTemporaryObject(windowComponent, testCase, { firstFile: fileUrl(file) });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        tryCompare(track, "busy", false, 60000);
        const usual = track.summary;
        controllerFixture.storeRawSetting("music/analysisStaticGridsOnly", true);
        track.load(fileUrl(file));
        tryCompare(track, "busy", false, 60000);
        const asked = track.summary;
        verify(usual.indexOf("tempo moves") >= 0, usual);
        verify(asked.indexOf("steady tempo") >= 0, asked);
    }

    // A whole BPM preferred: a drummer steady at 126 BPM whose hits
    // scatter 12 ms around the beat is followed without it, and with it
    // gets one straight grid at 126 (GridShape::StraightWholeBpm), which
    // is a steady tempo and not one that moves.
    function test_aStraightGridAtAWholeBpmIsASteadyTempo() {
        const file = stickFixture.scratchDirectory() + "/metronome/a drummer at 126.wav";
        verify(artworkFixture.writeScatteredBeatWav(file, 126, 12));
        const metronome = createTemporaryObject(windowComponent, testCase, { firstFile: fileUrl(file) });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "");
        const usual = track.summary;
        verify(usual.indexOf("tempo moves") >= 0, usual);
        controllerFixture.storeRawSetting("music/analysisPreferWholeBpm", true);
        track.load(fileUrl(file));
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "");
        const asked = track.summary;
        verify(asked.indexOf("126.00 BPM") === 0, asked);
        verify(asked.indexOf("steady tempo") > 0, asked);
    }

    // A link dropped while a file is listened to: refused, and the words
    // are there once the listening ends, beside the file's beats. Dropped
    // again while the file plays, it does not stop the file.
    function test_aLinkDroppedWhileListeningIsSaidSoWhenItEnds() {
        const file = stickFixture.scratchDirectory() + "/metronome/a link while listening.wav";
        verify(artworkFixture.writeBeatWav(file, 24, 120));
        const metronome = createTemporaryObject(windowComponent, testCase, { firstFile: fileUrl(file) });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        compare(track.busy, true);
        metronome.dropped("https://example.org/song.mp3");
        compare(track.busy, true, "the link leaves the listening be");
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "Only a file on this computer can be played");
        compare(findChild(metronome, "metronomeSummary").text, track.error);
        verify(track.beatCount >= 44, "beats: " + track.beatCount);
        tryCompare(metronome, "playing", true, 10000);
        metronome.dropped("https://example.org/song.mp3");
        compare(metronome.playing, true, "a refused link does not stop what plays");
        compare(track.title, "a link while listening");
    }

    // The whole of it on a file with a beat: found, summed up, timed,
    // and what the robot and the strips ask is answered.
    function test_aFileWithABeatIsAnalysedAndItsBeatsAreThere() {
        const file = stickFixture.scratchDirectory() + "/metronome/two beats a second.wav";
        verify(artworkFixture.writeBeatWav(file, 24, 120));
        const metronome = createTemporaryObject(windowComponent, testCase, { firstFile: fileUrl(file) });
        verify(metronome !== null);
        const track = findChild(metronome, "metronomeTrack");
        tryCompare(track, "busy", false, 60000);
        compare(track.error, "");
        compare(track.title, "two beats a second");
        // 24 s at 120 BPM from 0.25 s: 48 beats, give or take the ends.
        verify(track.beatCount >= 44 && track.beatCount <= 50, "beats: " + track.beatCount);
        verify(track.summary.indexOf("120.0") === 0 || track.summary.indexOf("119.9") === 0, track.summary);
        verify(track.summary.indexOf("steady tempo") > 0, track.summary);
        verify(/^Analysed in \d+\.\d\d s, \d+\.\d\d s with decoding$/.test(track.timing), track.timing);
        compare(findChild(metronome, "metronomeTiming").text, track.timing);
        compare(findChild(metronome, "metronomeTitle").text, "two beats a second");
        compare(findChild(metronome, "metronomeLower").visible, true);
        verify(Math.abs(track.lengthMs - 24000) < 200, "length: " + track.lengthMs);
        // The beats lie half a second apart, on the thumps (the first at
        // 250 ms), and each is handed out with its number.
        const beats = track.beatsBetween(5000, 7000);
        compare(beats.length, 8, "four beats in two seconds, each with its number: " + beats);
        for (let i = 0; i < beats.length; i += 2) {
            const off = ((beats[i] - 250) % 500 + 500) % 500;
            verify(Math.min(off, 500 - off) < 25, "a beat " + off + " ms off the thump: " + beats);
            compare(track.beatAt(beats[i] + 1), beats[i + 1]);
        }
        compare(beats[2] - beats[0] > 480 && beats[2] - beats[0] < 520, true);
        const phase = track.phaseAt(beats[0] + (beats[2] - beats[0]) / 4);
        verify(Math.abs(phase - 0.25) < 0.01, "a quarter of the way to the next beat: " + phase);
        // Loud where a thump is, quiet between two.
        const loud = track.levels(beats[0] - 20, beats[0] + 60, 1)[0];
        const quiet = track.levels(beats[0] + 300, beats[0] + 400, 1)[0];
        verify(loud > 0.3 && quiet < loud / 4, "thump " + loud + ", between " + quiet);
    }
}
