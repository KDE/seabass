// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

TestCase {
    id: testCase
    name: "PlayerBar"
    width: 820
    height: 200
    visible: true
    when: windowShown

    Component {
        id: barComponent
        PlayerBar { width: 800 }
    }

    function fakeController() {
        return {title: "Major Tom", artist: "DJ Amador", artworkPath: "", position: 0, duration: 372000,
                playing: false, errorMessage: "", waveform: [], cues: [], calls: [], trackSerial: 1,
                beatTicksAt: function(durationMs, widthPx) { return []; },
                togglePlay: function() { this.calls.push("togglePlay"); },
                seek: function(ms) { this.calls.push("seek"); },
                stop: function() { this.calls.push("stop"); }};
    }

    // The bar's two small buttons have no padding on any side, under any
    // style: FluentWinUI3 sets a button's sides itself, which `padding`
    // alone does not reach (#230).
    function test_theSmallButtonsHaveNoPadding() {
        const bar = createTemporaryObject(barComponent, testCase, {controller: fakeController()});
        verify(bar !== null);
        for (const name of ["closePlayerButton", "openWaveformPopupButton"]) {
            const button = findChild(bar, name);
            verify(button !== null, name);
            compare([button.topPadding, button.bottomPadding, button.leftPadding, button.rightPadding],
                    [0, 0, 0, 0], name);
        }
    }

    // The bar names the loaded track's tempo and key, the key in the
    // notation setting, and "-" for what the track lacks (#391).
    function test_theBarShowsTheTracksBpmAndKey() {
        const withData = Object.assign(fakeController(), {bpm: 127.5, musicKey: "8A"});
        const bar = createTemporaryObject(barComponent, testCase, {controller: withData, settings: {keyNotation: "camelot"}});
        verify(bar !== null);
        waitForRendering(bar);
        compare(findChild(bar, "playerBpm").text, "127.5 BPM");
        compare(findChild(bar, "playerKey").keyName, "8A");
        compare(findChild(bar, "playerKey").notation, "camelot");
        bar.settings = {keyNotation: "traditional"};
        compare(findChild(bar, "playerKey").notation, "traditional");

        const without = createTemporaryObject(barComponent, testCase, {controller: fakeController()});
        waitForRendering(without);
        compare(findChild(without, "playerBpm").text, "-");
        compare(findChild(without, "playerKey").keyName, "");
        verify(findChild(without, "playerBpm").visible && findChild(without, "playerKey").visible);

        // A file played from a folder: no library says either (#458).
        const folder = createTemporaryObject(barComponent, testCase,
            {controller: Object.assign(fakeController(), {currentFormat: "folder"})});
        waitForRendering(folder);
        verify(!findChild(folder, "playerBpm").visible && !findChild(folder, "playerKey").visible);
    }

    // Out of the way until the pointer is over the player, in its top
    // right corner, and closing stops playback.
    function test_closeAppearsOnHoverAndStopsPlayback() {
        var bar = createTemporaryObject(barComponent, testCase, {controller: fakeController()});
        verify(bar !== null);
        waitForRendering(bar);
        var close = findChild(bar, "closePlayerButton");
        verify(close !== null, "the player must have a close button");
        compare(close.visible, false, "hidden until the pointer is over the player");

        mouseMove(bar, bar.width / 2, bar.height / 2);
        tryCompare(close, "visible", true);
        var corner = close.mapToItem(bar, close.width, 0);
        compare(Math.round(corner.x), Math.round(bar.width), "flush with the right edge");
        compare(Math.round(corner.y), 0, "flush with the top edge");
        // And clear of the time beside it.
        var time = findChild(bar, "playerTime");
        verify(time !== null);
        var timeRight = time.mapToItem(bar, time.width, 0).x;
        var closeLeft = close.mapToItem(bar, 0, 0).x;
        verify(timeRight <= closeLeft, "the close button must not cover the time (" + timeRight + " vs " + closeLeft + ")");

        mouseClick(close);
        verify(bar.controller.calls.indexOf("stop") >= 0, "closing must stop playback");
    }

    // A cover the stick does not have: the fallback where there is one,
    // and where there is none no square at all, not an empty one.
    // The cover in the bar is the same cover as the ring on the detail
    // pane: a click on it opens the same fullscreen view.
    function test_theCoverOpensTheFullscreenRing() {
        const controller = fakeController();
        controller.artworkPath = browseFixture.presentArtworkUrl();
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        const art = findChild(bar, "playerArtwork");
        tryCompare(art, "visible", true, 3000);
        // Visible is not yet clickable: the cover now loads in the
        // background and becomes visible when it arrives, and the layout
        // gives it its square a polish later. A click on its centre before
        // then lands beside it -- the test failed that way now and then.
        tryCompare(art, "width", 64, 3000);
        waitForRendering(bar);
        const fullscreen = findChild(bar, "playerBarFullscreen");
        verify(fullscreen !== null);
        compare(fullscreen.visible, false);
        mouseClick(art);
        tryCompare(fullscreen, "visible", true, 3000);
        fullscreen.close();
        tryCompare(fullscreen, "visible", false, 3000);
    }

    function test_aMissingCoverFallsBackOrLeavesNoGap() {
        const controller = fakeController();
        controller.artworkPath = browseFixture.missingArtworkUrl();
        controller.fallbackArtworkPath = browseFixture.presentArtworkUrl();
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        const art = findChild(bar, "playerArtwork");
        tryCompare(art, "showing", "fallback");
        compare(art.visible, true);
        bar.destroy();
        wait(0);

        const bare = fakeController();
        bare.artworkPath = browseFixture.missingArtworkUrl();
        const noArt = createTemporaryObject(barComponent, testCase, {controller: bare});
        const missing = findChild(noArt, "playerArtwork");
        tryCompare(missing, "sourceFailed", true);
        compare(missing.showing, "");
        compare(missing.visible, false, "no empty square before the title");
        waitForRendering(noArt);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(noArt).save(screenshotDir + "/player-bar-missing-art.png");
        }
    }

    // A controller whose properties notify, for the tests of the play
    // key: it follows the loaded track's catalog and the playing state
    // through bindings, which a plain JS object never tells about.
    Component {
        id: liveController
        QtObject {
            property string currentFormat: "rekordbox"
            property bool playing: false
            property string title: "Major Tom"
            property string artist: "DJ Amador"
            property string artworkPath: ""
            property string fallbackArtworkPath: ""
            property int position: 0
            property int duration: 372000
            property string errorMessage: ""
            property var waveform: []
            // As the real player hands it over with the loaded track's data.
            property string waveformLook: currentFormat === "engine" ? "engine" : "rekordbox-3band"
            property var cues: []
            property int trackSerial: 1
            property bool extractingAudio: false
            property bool playWhenExtracted: false
            property bool damagedInBackup: false
            property var calls: []
            // As the real player (PlaybackController::seek): the position
            // has already moved when it says so.
            signal seeked(real positionMs)
            function beatTicksAt(durationMs, widthPx) { return []; }
            function togglePlay() { playing = !playing; }
            function seek(ms) { calls.push("seek"); }
            function stop() { calls.push("stop"); }
        }
    }

    function sameColor(a, b) {
        return Qt.colorEqual(String(a), String(b));
    }

    // The rim's pixel at the middle of the key's left edge, one pixel
    // inside the face's inset: on the straight side of either form. The
    // bar is grabbed, not the key: a grab of the key alone came back
    // shifted by the Frame's padding, twelve columns of window before
    // the key's own first pixel.
    function rimPixel(bar, key) {
        const image = grabImage(bar);
        const at = key.mapToItem(bar, Theme.transportFaceInset + 1, key.height / 2);
        return PixelScale.pixel(image, bar, at.x, at.y);
    }
    function isGreenish(c) {
        return c.g > c.r + 0.25 && c.g > c.b + 0.25;
    }
    function isGrey(c) {
        return Math.abs(c.r - c.g) < 0.08 && Math.abs(c.g - c.b) < 0.08;
    }

    // The key takes the form of the deck the track plays on: a round pad
    // for either Rekordbox catalog, a wide rectangular key for Engine, and
    // it morphs from one to the other when the library changes.
    function test_theKeyTakesTheDecksForm() {
        const controller = createTemporaryObject(liveController, testCase, {currentFormat: "rekordbox"});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        waitForRendering(bar);
        const key = findChild(bar, "playButton");
        verify(key !== null, "the player must have a play key");
        compare(key.width, Theme.transportPadSize, "DeviceLibrary: the pad");
        compare(key.height, Theme.transportPadSize);
        compare(key.radius, key.height / 2, "round: its corner is half its height");
        waitForRendering(bar);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(bar).save(screenshotDir + "/player-bar-rekordbox-paused.png");
        }

        controller.currentFormat = "onelibrary";
        wait(Theme.arrivalTransitionDuration + 50);
        compare(key.width, Theme.transportPadSize, "OneLibrary plays on the same decks: the same pad");
        compare(key.radius, key.height / 2);

        controller.currentFormat = "engine";
        let sawBetween = false;
        const seen = function() {
            if (key.width < Theme.transportKeyWidth - 1 && key.width > Theme.transportPadSize + 1) {
                sawBetween = true;
            }
        };
        key.widthChanged.connect(seen);
        tryCompare(key, "width", Theme.transportKeyWidth);
        key.widthChanged.disconnect(seen);
        verify(sawBetween, "the change of form is a movement, not a snap");
        tryCompare(key, "radius", Theme.transportKeyRadius, 1000, "Engine: the rectangular key's corner");
        verify(key.radius < key.height / 4, "rectangular, not round: " + key.radius);
        waitForRendering(bar);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(bar).save(screenshotDir + "/player-bar-engine-paused.png");
        }
    }

    // The waveform is drawn in the look its data has, as the controller
    // hands it over: Engine's for an Engine track, rekordbox's for one
    // from either rekordbox catalog. A face on its way out keeps the look
    // of the track it shows.
    function test_theWaveformTakesTheLibrarysLook() {
        const controller = createTemporaryObject(liveController, testCase, {currentFormat: "engine"});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        const face = findChild(bar, "playerFace");
        const waveform = findChild(face, "playerWaveform");
        compare(waveform.look, "engine", "Engine OS: Engine's look");
        controller.currentFormat = "rekordbox";
        compare(waveform.look, "rekordbox-3band", "DeviceLibrary: rekordbox's");
        controller.waveformLook = "rekordbox-blue";
        compare(waveform.look, "rekordbox-blue", "an export without 3Band data: rekordbox's Blue");
        compare(waveform.bottomAnchored, true, "rekordbox's overview stands on the bottom edge");

        controller.waveformLook = "engine";
        face.freeze();
        controller.waveformLook = "rekordbox-3band";
        compare(waveform.look, "engine", "a frozen face keeps its track's look");
        compare(waveform.bottomAnchored, false, "Engine's is centred");
    }

    // Playing: the rim and the glyph are lit green, and stay lit. The
    // press reaches the controller.
    function test_playingLightsTheRim() {
        const controller = createTemporaryObject(liveController, testCase, {playing: true});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        waitForRendering(bar);
        const key = findChild(bar, "playButton");
        const rim = findChild(bar, "playRim");
        compare(key.light, 1);
        compare(rim.opacity, 1);
        verify(sameColor(rim.border.color, Theme.transportLit));
        compare(key.morph, 1, "the pause bars");
        verify(isGreenish(rimPixel(bar, key)), "the rim is painted green while playing, got " + rimPixel(bar, key));
        wait(Theme.transportBlinkHalfPeriod + 100);
        compare(key.light, 1, "and does not blink while playing");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(bar).save(screenshotDir + "/player-bar-rekordbox-playing.png");
        }

        mouseClick(key);
        tryCompare(controller, "playing", false);
    }

    // Paused on the Pioneer pad the light steps between off and on,
    // once a second in equal halves; on the Denon key it breathes,
    // never out and never fully on.
    function test_pausedIsTheDecksIdleSignal() {
        const controller = createTemporaryObject(liveController, testCase, {currentFormat: "rekordbox", playing: false});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        waitForRendering(bar);
        const key = findChild(bar, "playButton");

        let values = [];
        const note = function() { values.push(key.light); };
        key.lightChanged.connect(note);
        tryVerify(function() { return values.indexOf(0) >= 0 && values.indexOf(1) >= 0; },
                  2 * Theme.transportBlinkHalfPeriod + 500, "the Pioneer pad blinks off and on");
        verify(values.every(function(v) { return v === 0 || v === 1; }), "in steps, never a fade: " + values);
        key.lightChanged.disconnect(note);
        // Off: the rim is not painted, the face shows through.
        tryCompare(key, "light", 0);
        verify(isGrey(rimPixel(bar, key)), "the rim is dark while the blink is off, got " + rimPixel(bar, key));
        tryCompare(key, "light", 1);
        verify(isGreenish(rimPixel(bar, key)), "and green while it is on, got " + rimPixel(bar, key));

        controller.currentFormat = "engine";
        tryCompare(key, "width", Theme.transportKeyWidth);
        values = [];
        key.lightChanged.connect(note);
        tryVerify(function() { return values.length > 8; }, 2000, "the Denon key breathes");
        key.lightChanged.disconnect(note);
        verify(values.every(function(v) { return v > 0 && v < 1; }), "never out, never fully lit: " + values);
        verify(values.some(function(v) { return v !== values[0]; }), "and moving");

        // Playing again ends the idle signal at once, at full light.
        controller.playing = true;
        compare(key.light, 1);
        wait(Theme.transportBreathHalfPeriod / 2);
        compare(key.light, 1);
    }

    // While the loaded track's audio is still being extracted from a
    // browsed backup's archive (#226), the bar says so. The text carries
    // no em-dash and no "--".
    function test_theBarShowsTheExtractingState() {
        const controller = createTemporaryObject(liveController, testCase, {extractingAudio: false});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        waitForRendering(bar);
        const label = findChild(bar, "extractingLabel");
        verify(label !== null, "the player bar must have an extracting label");
        compare(label.visible, false, "nothing is shown while the audio is there");
        const height = bar.implicitHeight;
        verify(label.text.indexOf("--") < 0, "no \"--\" in the extracting text: " + label.text);
        verify(label.text.indexOf("\u2014") < 0, "no em-dash in the extracting text: " + label.text);
        controller.extractingAudio = true;
        tryCompare(label, "visible", true);
        verify(label.text.length > 0, "the extracting state says something");
        waitForRendering(bar);
        compare(bar.implicitHeight, height, "the bar keeps its height");
        controller.extractingAudio = false;
        tryCompare(label, "visible", false);
    }

    // A track whose data is damaged in the backup still plays, with this
    // warning where a refusal would show (#226). The text carries no
    // em-dash and no "--".
    function test_theBarShowsTheDamagedWarning() {
        const controller = createTemporaryObject(liveController, testCase, {damagedInBackup: false});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        waitForRendering(bar);
        const label = findChild(bar, "damagedWarningLabel");
        verify(label !== null, "the player bar must have a damaged warning label");
        compare(label.visible, false, "no warning while the track is intact");
        compare(label.text, "This track is damaged in the backup. It may skip or stop early.");
        verify(label.text.indexOf("--") < 0, "no \"--\" in the warning text: " + label.text);
        verify(label.text.indexOf("\u2014") < 0, "no em-dash in the warning text: " + label.text);
        controller.damagedInBackup = true;
        tryCompare(label, "visible", true);
        // No warning while a player error is shown: the refusal says more.
        controller.errorMessage = "audio file not found";
        tryCompare(label, "visible", false);
        controller.errorMessage = "";
        tryCompare(label, "visible", true);
        controller.damagedInBackup = false;
        tryCompare(label, "visible", false);
    }

    // A track that will play once its audio is out of the backup shows
    // the pause key, which is what a press does then.
    function test_theKeyShowsPauseWhileTheExtractWillPlay() {
        const controller = createTemporaryObject(liveController, testCase, {playing: false, extractingAudio: true});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        const key = findChild(bar, "playButton");
        compare(key.morph, 0);
        controller.playWhenExtracted = true;
        tryCompare(key, "morph", 1);
        compare(key.light, 1);
        wait(50);
        compare(key.light, 1, "lit, not blinking");
        controller.playWhenExtracted = false;
        tryCompare(key, "morph", 0);
    }

    // The play triangle folds into the pause bars over the morph
    // duration, passing through the shapes in between, and back.
    function test_theGlyphFoldsRatherThanSwaps() {
        const controller = createTemporaryObject(liveController, testCase, {playing: false});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        waitForRendering(bar);
        const key = findChild(bar, "playButton");
        compare(key.morph, 0, "the triangle");

        let between = 0;
        const note = function() { if (key.morph > 0.05 && key.morph < 0.95) { ++between; } };
        key.morphChanged.connect(note);
        controller.playing = true;
        compare(key.morph < 1, true, "not there yet at the instant of the press");
        tryCompare(key, "morph", 1, Theme.transportMorphDuration + 500);
        verify(between >= 2, "passed through the fold (" + between + " frames)");
        controller.playing = false;
        tryCompare(key, "morph", 0, Theme.transportMorphDuration + 500);
        key.morphChanged.disconnect(note);
    }
    // A file played from a folder (#458) is in no library: no details to
    // show and no waveform to zoom into. The now playing view stays.
    function test_aFileFromAFolderHasNoDetailsAndNoZoom() {
        const bar = createTemporaryObject(barComponent, testCase,
            {controller: Object.assign(fakeController(), {currentFormat: "folder"})});
        verify(bar !== null);
        waitForRendering(bar);
        compare(findChild(bar, "openTrackDetailsButton").visible, false);
        compare(findChild(bar, "openWaveformPopupButton").visible, false);
        compare(findChild(bar, "openNowPlayingButton").visible, true);
        const library = createTemporaryObject(barComponent, testCase,
            {controller: Object.assign(fakeController(), {currentFormat: "engine"})});
        waitForRendering(library);
        compare(findChild(library, "openTrackDetailsButton").visible, true);
        compare(findChild(library, "openWaveformPopupButton").visible, true);
    }

    // Two small buttons beside the waveform zoom: the "now playing" view
    // the cover already opens, and the details of the loaded track.
    function test_nowPlayingAndDetailsButtons() {
        const controller = fakeController();
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        waitForRendering(bar);
        const view = findChild(bar, "openNowPlayingButton");
        const details = findChild(bar, "openTrackDetailsButton");
        verify(view !== null, "a button for the now playing view");
        verify(details !== null, "a button for the track's details");
        compare(view.iconName, "view-fullscreen");
        compare(details.iconName, "view-list-details");
        verify(view.ToolTip.text.length > 0 && details.ToolTip.text.length > 0, "each has a tooltip");
        verify(view.ToolTip.text !== details.ToolTip.text);
        for (const button of [view, details]) {
            compare([button.topPadding, button.bottomPadding, button.leftPadding, button.rightPadding],
                    [0, 0, 0, 0], button.objectName);
        }

        const fullscreen = findChild(bar, "playerBarFullscreen");
        compare(fullscreen.visible, false);
        mouseClick(view);
        tryCompare(fullscreen, "visible", true, 3000);
        fullscreen.close();
        tryCompare(fullscreen, "visible", false, 3000);

        const asked = createTemporaryObject(spyComponent, testCase, {target: bar, signalName: "trackDetailsRequested"});
        mouseClick(details);
        compare(asked.count, 1, "the details of the playing track are asked for");
    }
    Component { id: spyComponent; SignalSpy {} }

    // The time left going up and down while playing (it should only fall)
    // earns a small joke, now and then: after a few jumps back within a
    // short while, never in the time played, never while paused, and at
    // most once in noteGapMs.
    function jumpBack(controller, times) {
        for (let i = 0; i < times; ++i) {
            controller.position += 1000;
            wait(5);
            controller.position -= 3000;
            wait(5);
        }
    }
    function test_aTimeLeftThatJumpsAroundIsGentlyJokedAbout() {
        const controller = createTemporaryObject(liveController, testCase, {playing: true, position: 100000});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller, noteGapMs: 600});
        waitForRendering(bar);
        const note = findChild(bar, "timingNote");
        verify(note !== null, "the note is there");
        const confused = "You know, I'm confused by the timings here as well...";
        const time = findChild(bar, "playerTime");

        // The time played: the same jumps say nothing.
        jumpBack(controller, 4);
        wait(100);
        compare(note.showing, false, "time played: nothing said");

        mouseClick(time);
        verify(time.showsLeft, "the time left is shown");
        // Playing on as it should: nothing.
        for (let i = 0; i < 10; ++i) {
            controller.position += 1000;
            wait(2);
        }
        compare(note.showing, false, "smooth: nothing said");
        // Paused: nothing.
        controller.playing = false;
        jumpBack(controller, 4);
        compare(note.showing, false, "paused: nothing said");
        controller.playing = true;

        jumpBack(controller, 1);
        compare(note.showing, false, "one jump is a seek, not confusion");
        jumpBack(controller, 3);
        tryCompare(note, "showing", true, 1000);
        compare(note.text, confused);

        // Again at once: not twice within the gap.
        note.dismiss();
        jumpBack(controller, 4);
        compare(note.showing, false, "rate limited");
        wait(700);
        jumpBack(controller, 4);
        tryCompare(note, "showing", true, 1000);
    }
    // The window lays the page and the bar out in a column, as Main.qml
    // does: a page's floating Save button (anchored in the page's corner)
    // ends above the bar while a track plays, never under it, and the page
    // gets its room back when the bar goes.
    Component {
        id: windowLikeComponent
        ColumnLayout {
            id: windowLike
            property alias bar: playerBar
            property alias save: saveButton
            width: 800
            height: 500
            spacing: 0
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
                SaveOverlayButton {
                    id: saveButton
                    session: ({dirty: true, pendingCount: 2, state: "idle", pendingDescriptions: ["a", "b"]})
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.margins: 24
                }
            }
            PlayerBar {
                id: playerBar
                Layout.fillWidth: true
                visible: windowLike.controller.hasTrack
                controller: windowLike.controller
            }
            property var controller: null
        }
    }
    function test_theSaveButtonStaysAboveThePlayerBar() {
        const controller = fakeController();
        controller.hasTrack = true;
        const window = createTemporaryObject(windowLikeComponent, testCase, {controller: controller});
        verify(window !== null);
        waitForRendering(window);
        verify(window.save.visible);
        const saveBottom = window.save.mapToItem(window, 0, window.save.height).y;
        verify(window.bar.visible && window.bar.height > 0);
        verify(saveBottom + 24 <= window.bar.y + 0.5, "Save ends above the bar: " + saveBottom + " vs " + window.bar.y);
        verify(window.save.mapToItem(window, window.save.width, 0).x <= window.width - 24 + 0.5);
    }
    // A seek back that the user made (a key, a click on the waveform) is
    // not the time left misbehaving: the player says it seeked, and the
    // position that follows is not counted. Switching between the time
    // played and the time left starts the count again.
    function test_seeksAndModeChangesAreNoConfusion() {
        const controller = createTemporaryObject(liveController, testCase, {playing: true, position: 200000});
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller, noteGapMs: 600});
        waitForRendering(bar);
        const note = findChild(bar, "timingNote");
        const time = findChild(bar, "playerTime");
        mouseClick(time);
        verify(time.showsLeft);
        for (let i = 0; i < 5; ++i) {
            controller.position -= 5000;
            controller.seeked(controller.position);
            wait(5);
        }
        wait(100);
        compare(note.showing, false, "seeks back are the user's doing");

        jumpBack(controller, 2);
        mouseClick(time);
        mouseClick(time);
        verify(time.showsLeft);
        jumpBack(controller, 1);
        wait(100);
        compare(note.showing, false, "the count began again with the mode");
    }
}
