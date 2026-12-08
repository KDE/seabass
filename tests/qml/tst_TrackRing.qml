// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// TrackRing's own reckoning: what it takes from the waveform and which
// cover file it asks for. What the shader then draws
// is tests/qml-shader's business -- this suite runs on the offscreen
// platform, where no shader draws anything.
TestCase {
    id: testCase
    name: "TrackRing"
    width: 400
    height: 400
    visible: true
    when: windowShown

    Component {
        id: ringComponent
        TrackRing { width: 400; height: 400 }
    }

    function make(properties) {
        var ring = createTemporaryObject(ringComponent, testCase, properties || {});
        verify(ring !== null, "the ring did not instantiate");
        return ring;
    }

    // The suite's platform has the software scene graph. There the ring
    // must say so, and draw nothing, so its caller keeps the plain art.
    // What the ring does with the platform it finds. This suite runs on a
    // real display with Mesa's software OpenGL, so `available` is true
    // here and the shader and its cue marks are drawn; on a machine
    // without one the same case requires them gone. The parts either
    // way have to agree with each other, which is the thing worth
    // asserting: a visible shader with no cue marks, or cue marks over
    // nothing, would both be wrong.
    function test_theShaderAndItsCueMarksFollowTheSamePlatform() {
        const ring = make({cueData: [{positionMs: 1000, color: "#ff0000"}], trackDurationMs: 4000});
        const canDraw = ring.available;
        // Where the harness says a shader is expected, "it cannot draw"
        // is a failure and not a branch: otherwise a build without
        // ShaderTools takes the empty path everywhere and the ring goes
        // untested under a green suite.
        if (typeof shaderExpected !== "undefined" && shaderExpected) {
            verify(canDraw, "this run is on a display with a shader, so the ring must be drawable");
        }
        compare(findChild(ring, "ringShader").visible, canDraw,
                canDraw ? "a shader runs here, so the ring is drawn"
                        : "no shader runs here, so the ring is not");
        const mark = findChild(ring, "ringCueMark");
        if (canDraw) {
            verify(mark !== null, "cue marks belong to a ring that is drawn");
        } else {
            compare(mark, null, "and have no business over one that is not");
        }
    }

    function test_theBassIsTheLowBandUnderThePlayhead() {
        var waveform = [{low: 0.1, mid: 0, high: 0}, {low: 0.9, mid: 0, high: 0},
                        {low: 0.4, mid: 0, high: 0}, {low: 0.7, mid: 0, high: 0}];
        var ring = make({waveformData: waveform, playing: true, progress: 0.30});
        compare(ring.bass, 0.9, "30% of four columns is the second");
        ring.progress = 0.80;
        compare(ring.bass, 0.7);
        ring.progress = 1.0;
        compare(ring.bass, 0.7, "the very end is still the last column, not one past it");
        ring.playing = false;
        compare(ring.bass, 0, "a paused track holds still");
        ring.playing = true;
        ring.progress = -1;
        compare(ring.bass, 0, "no playhead, no bass");
    }

    // An older rekordbox preview is one number per column, not three.
    function test_aSingleBandWaveformCountsAsItsOwnBass() {
        var ring = make({waveformData: [0.2, 0.6], playing: true, progress: 0.75});
        compare(ring.bass, 0.6);
    }

    // Where the player can measure the audio, that is what the ring
    // moves to: it has the beat in it, and the waveform has not.
    function test_liveLevelsWinOverTheWaveform() {
        var ring = make({waveformData: [{low: 0.1, mid: 0.2, high: 0.3}], playing: true, progress: 0.5,
                         liveLevels: true, liveLow: 0.9, liveMid: 0.6, liveHigh: 0.4});
        compare(ring.bass, 0.9);
        compare(ring.mid, 0.6);
        compare(ring.high, 0.4);
        ring.liveLevels = false;
        compare(ring.bass, 0.1, "without them, the column under the playhead");
        compare(ring.mid, 0.2);
        compare(ring.high, 0.3);
        ring.liveLevels = true;
        ring.playing = false;
        compare(ring.bass + ring.mid + ring.high, 0, "and a paused track holds still either way");
    }

    function test_aBeatStartsARippleOnlyWhilePlaying() {
        var ring = make({playing: true, animated: false, time: 12.5});
        verify(ring.rippleAge > 1, "no beat yet, no ripple: its age is past the shader's one second");
        ring.beatCount = 1;
        compare(ring.rippleAge, 0, "a beat starts one");
        ring.time = 12.8;
        fuzzyCompare(ring.rippleAge, 0.3, 0.0001);
        ring.beatCount = 2;
        compare(ring.rippleAge, 0, "and the next beat the next");

        ring.time = 20;
        ring.playing = false;
        ring.beatCount = 3;
        verify(ring.rippleAge > 1, "a beat that arrives after the pause starts nothing");
    }

    // ---- keeping time by the beat grid ----

    function gridRing(extra) {
        var times = [];
        var numbers = [];
        for (var i = 0; i < 64; ++i) {
            times.push(1000 + i * 500);      // 120 BPM from one second in
            numbers.push(i % 4 + 1);
        }
        var properties = {playing: true, animated: false, visualLeadMs: 0, beatTimesMs: times, beatNumbers: numbers};
        for (var key in extra) {
            properties[key] = extra[key];
        }
        return make(properties);
    }

    // With a grid the ripple is a function of the position and nothing
    // else: no beat has to be noticed, so none can be noticed late.
    function test_theGridSaysWhenTheBeatIs() {
        var ring = gridRing();
        compare(ring.hasBeatGrid, true);
        ring.positionMs = 400;
        verify(ring.rippleAge > 100, "before the first beat there is none to ripple from");
        ring.positionMs = 1000;
        compare(ring.rippleAge, 0, "on the first beat");
        compare(ring.beatInBar, 1);
        ring.positionMs = 2625;
        fuzzyCompare(ring.rippleAge, 0.125, 0.0001, "an eighth of a second after the fourth");
        compare(ring.beatInBar, 4);
        compare(ring.beatLengthMs, 500);
        fuzzyCompare(ring.rippleSpan, 0.425, 0.0001, "the ripple takes most of a beat to cross, whatever the tempo");
        ring.positionMs = 1000 + 63 * 500 + 5000;
        verify(ring.rippleAge > 100, "and the grid ends where it ends");

        // The player's own beat detector is not asked while there is a grid.
        ring.positionMs = 2625;
        ring.beatCount = 5;
        fuzzyCompare(ring.rippleAge, 0.125, 0.0001);
    }

    function test_theDownbeatRipplesHarder() {
        var ring = gridRing({liveLevels: true, liveLow: 1});
        ring.advance(0.1);                  // the music has been loud
        ring.positionMs = 1000;
        var downbeat = ring.rippleStrength;
        ring.positionMs = 1500;
        verify(ring.rippleStrength < downbeat * 0.7, "one is stronger than two: " + downbeat + " against " + ring.rippleStrength);
    }

    // The eye is behind the ear, so the display runs a little ahead.
    function test_theDisplayLeadsTheAudioALittle() {
        var ring = gridRing({visualLeadMs: 25});
        ring.positionMs = 1475;
        compare(ring.rippleAge, 0, "25 ms before the beat is heard, it is shown");
    }

    // The player reports its position in steps. Between them the ring
    // carries it forward itself, and takes a report as a nudge.
    function test_thePositionIsCarriedForwardBetweenReports() {
        var ring = gridRing();
        ring.positionMs = 2000;
        compare(ring.smoothPositionMs, 2000, "the first report, a jump, is taken as it is");
        ring.advance(0.1);
        fuzzyCompare(ring.smoothPositionMs, 2100, 0.001, "a tenth of a second later it is a tenth of a second on");
        fuzzyCompare(ring.rippleAge, 0.1, 0.0001, "and so is the beat");
        ring.positionMs = 2110;
        fuzzyCompare(ring.smoothPositionMs, 2101.5, 0.001, "a report 10 ms off is a nudge, not a jump");
        ring.positionMs = 9000;
        compare(ring.smoothPositionMs, 9000, "a seek is a jump");

        ring.playing = false;
        ring.advance(0.5);
        compare(ring.smoothPositionMs, 9000, "and paused, nothing is carried anywhere");
    }

    // The grid says when; the audio says how hard. A breakdown has a grid
    // all the same and must not pulse as though it had a kick.
    function test_thePulseIsAsStrongAsTheMusicIs() {
        var ring = gridRing({liveLevels: true, liveLow: 1});
        ring.advance(0.1);
        ring.positionMs = 5000;                       // on a beat
        verify(ring.bass > 0.95, "in a drop the beat lands at full strength, got " + ring.bass);
        ring.positionMs = 5250;                       // halfway to the next
        verify(ring.bass < 0.25, "and has died away by half way, got " + ring.bass);

        ring.liveLow = 0;                             // the breakdown
        ring.advance(2.0);
        ring.positionMs = 8000;                       // on a beat again
        verify(ring.bass < 0.05, "with no bass in the music the beat barely shows, got " + ring.bass);
        verify(ring.rippleStrength < 0.3, "nor does its ripple, got " + ring.rippleStrength);
    }

    // ---- the cover as a platter, with a Technics' momentum ----

    function step(ring, seconds) {
        for (var t = 0; t < seconds - 1e-9; t += 1 / 60) {
            ring.advance(1 / 60);
        }
    }

    function test_theCoverDoesNotSpinUnlessAskedTo() {
        var ring = gridRing();
        step(ring, 2);
        compare(ring.artTurns, 0, "a cover is easier to recognise upright");
        compare(ring.platterSpeed, 0);
    }

    // Technics give 0.7 s from standstill to 33 1/3.
    function test_switchedOnItIsAtSpeedInSevenTenthsOfASecond() {
        var ring = gridRing({spinning: true});
        step(ring, 0.35);
        fuzzyCompare(ring.platterSpeed, ring.fullSpeed / 2, 0.02, "half way there at half time");
        step(ring, 0.35);
        fuzzyCompare(ring.platterSpeed, ring.fullSpeed, 0.01, "at speed after 0.7 s");
        step(ring, 5);
        fuzzyCompare(ring.platterSpeed, ring.fullSpeed, 0.0001, "and no faster, ever");

        var before = ring.artTurns;
        step(ring, 1.8);
        var moved = (ring.artTurns - before + 1) % 1;
        verify(moved < 0.01 || moved > 0.99, "33 1/3 rpm is one turn every 1.8 s, moved " + moved);
    }

    // Switching it off is cutting the power: nothing brakes, it runs out.
    function test_switchedOffItRunsOutLikeAPlatterWithThePowerCut() {
        var ring = gridRing({spinning: true});
        step(ring, 2);
        ring.spinning = false;

        var last = ring.platterSpeed;
        var speeds = [];
        for (var second = 1; second <= 12; ++second) {
            step(ring, 1);
            verify(ring.platterSpeed <= last, "it only ever slows");
            last = ring.platterSpeed;
            speeds.push(last);
        }
        verify(speeds[0] > ring.fullSpeed * 0.6, "a second on it has barely slowed: " + speeds[0]);
        verify(speeds[3] > ring.fullSpeed * 0.15, "four seconds on it is still turning: " + speeds[3]);
        compare(speeds[11], 0, "twelve seconds on it has stopped");
        compare(ring.artTurns, 0, "and come to rest upright, not askew");
        // Slowing fastest at first, as drag that grows with speed does.
        verify(ring.fullSpeed - speeds[0] > speeds[2] - speeds[3], "the run-out eases, it is not a straight line");
    }

    // Wherever in the turn the power is cut, it ends upright -- by running
    // out a little longer or shorter, not by being straightened after.
    function test_theRunOutEndsUprightWhereverItWasCutOff_data() {
        return [{tag: "cut off at 2.0 s", after: 2.0}, {tag: "at 2.3 s", after: 2.3}, {tag: "at 2.9 s", after: 2.9},
                {tag: "at 3.4 s", after: 3.4}, {tag: "at 3.7 s", after: 3.7}];
    }
    function test_theRunOutEndsUprightWhereverItWasCutOff(data) {
        var ring = gridRing({spinning: true});
        step(ring, data.after);
        ring.spinning = false;
        verify(ring.runOutDrag >= 0.67 && ring.runOutDrag <= 1.5, "the drag stays a platter's: " + ring.runOutDrag);
        var seconds = 0;
        while (ring.platterSpeed > 0 && seconds < 20) {
            step(ring, 0.1);
            seconds += 0.1;
        }
        verify(seconds > 4.5 && seconds < 12.5, "it ran out in " + seconds.toFixed(1) + " s");
        var offUpright = Math.min(ring.artTurns, 1 - ring.artTurns);
        verify(offUpright < 0.01, "and stopped within a hair of upright, not needing to be turned there: " + offUpright);
        step(ring, 1);
        compare(ring.artTurns, 0, "the hair is eased away");
    }

    // Cut off while it has barely started, it cannot coast a whole turn;
    // it stops and is eased home the short way.
    function test_cutOffBarelyMovingItIsEasedHome() {
        var ring = gridRing({spinning: true});
        step(ring, 0.15);
        ring.spinning = false;
        step(ring, 6);
        compare(ring.platterSpeed, 0);
        compare(ring.artTurns, 0);
    }

    // A turning cover holds its size; the swell returns as it runs out.
    function test_aTurningCoverDoesNotSwellWithTheBass() {
        var ring = gridRing({spinning: true});
        compare(ring.artSwell, 1, "at rest the cover swells with the bass as it always did");
        step(ring, 0.35);
        fuzzyCompare(ring.artSwell, 0.5, 0.03, "half way up to speed, half of it");
        step(ring, 1);
        compare(ring.artSwell, 0, "at speed, none");
        ring.spinning = false;
        step(ring, 3);
        verify(ring.artSwell > 0.3 && ring.artSwell < 1, "and it comes back with the run-out: " + ring.artSwell);
        step(ring, 12);
        compare(ring.artSwell, 1);
    }

    // Pausing is the deck's stop button: the brake, half a second.
    function test_pausedTheBrakeStopsItAndPlayingStartsItAgain() {
        var ring = gridRing({spinning: true});
        step(ring, 2);
        ring.playing = false;
        step(ring, 0.25);
        verify(ring.platterSpeed > 0 && ring.platterSpeed < ring.fullSpeed, "braking");
        step(ring, 0.3);
        compare(ring.platterSpeed, 0, "stopped within half a second");
        var rest = ring.artTurns;
        step(ring, 3);
        compare(ring.artTurns, rest, "and it stays where the brake left it: the record is still on");

        ring.playing = true;
        step(ring, 0.7);
        fuzzyCompare(ring.platterSpeed, ring.fullSpeed, 0.01, "play starts it again");
    }

    function test_rekordboxArtAsksForTheLargeCoverAndSettlesForTheSmall() {
        const small = "file:///nowhere/PIONEER/Artwork/00001/a16.jpg";
        const ring = make({artworkSource: small});
        compare(ring.largeArtworkSource, "file:///nowhere/PIONEER/Artwork/00001/a16_m.jpg");
        const art = findChild(ring, "ringArtwork");
        // Neither file exists; what matters is that it gave up on the
        // large one and asked for the one the library named -- through
        // the cover cache, like ArtworkImage asks for it.
        tryCompare(ring, "largeArtworkMissing", true);
        compare(art.source.toString(), "image://cover/" + encodeURIComponent(small));
    }

    function test_artFromAnywhereElseIsAskedForThroughTheCache() {
        const source = "file:///nowhere/engine-covers/cover-12.jpg";
        const ring = make({artworkSource: source});
        compare(ring.largeArtworkSource, "");
        compare(findChild(ring, "ringArtwork").source.toString(), "image://cover/" + encodeURIComponent(source));
    }

    // An Engine track whose cover is not on the stick: the ring tries
    // its own art, then the rekordbox copy's, large first.
    function test_aMissingCoverFallsBackToTheRekordboxArt() {
        const present = browseFixture.presentArtworkUrl();
        const ring = make({artworkSource: browseFixture.missingArtworkUrl(), fallbackArtworkSource: present});
        const art = findChild(ring, "ringArtwork");
        tryCompare(art, "status", Image.Ready);
        compare(art.source.toString(), "image://cover/" + encodeURIComponent(present));
    }

    // A track loaded from a browsed stick backup names artwork that is
    // only in the backup's archive: no file on disk, and the ring shows
    // it anyway, because it asks for the cover through the cache's
    // archive fallback (image://cover, #226). The large _m.jpg candidate
    // is asked for first, through the same provider, and given up on.
    function test_aBrowsedBackupTracksCoverShowsInTheRing() {
        const named = browseFixture.browsedBackupArtworkUrl();
        verify(named.indexOf("/PIONEER/Artwork/") >= 0, named);
        const ring = make({artworkSource: named});
        const art = findChild(ring, "ringArtwork");
        tryCompare(art, "status", Image.Ready, 10000);
        verify(art.source.toString().startsWith("image://cover/"), art.source.toString());
        compare(art.source.toString(), "image://cover/" + encodeURIComponent(named));
        compare(ring.largeArtworkMissing, true, "the _m.jpg the library did not name was tried first");
    }
}
