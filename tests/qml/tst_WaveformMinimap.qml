// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The overview strip of the waveform zoom popup (WaveformMinimap): the
// stretch the zoomed view shows, the hot cues with their numbers, the time
// played and left, and a click or drag that seeks. A fake player, no audio.
TestCase {
    id: testCase
    name: "WaveformMinimap"
    width: 1400
    height: 800
    visible: true
    when: windowShown

    readonly property real trackMs: 240000
    function grid(fromMs, toMs, beatMs) {
        const beats = [];
        let index = 0;
        for (let t = fromMs; t < toMs - 1e-6; t += beatMs || 500) {
            beats.push({timeMs: t, downbeat: index % 4 === 0});
            ++index;
        }
        return beats;
    }

    Component {
        id: fakePlayer
        QtObject {
            property bool hasTrack: true
            property string currentFormat: "rekordbox"
            property string currentSourceId: "7"
            property string currentLibraryPath: "/fixture/PIONEER"
            // The loaded track's file, as the real player reports it
            // (PlaybackController.currentFilePath): what the damage marks
            // are asked of (#197).
            property string currentFilePath: ""
            property string title: "Major Tom"
            property string artist: "DJ Amador"
            property real duration: testCase.trackMs
            property real position: 0
            property bool playing: false
            property var waveform: []
            property var cues: [{kind: "hot", hotCueNumber: 1, positionMs: 64000, color: "#ff0000", isLoop: false}]
            property int trackSerial: 1
            // The real player's: its length is known for this track. Bound,
            // so always known unless a test sets it.
            property int durationSerial: trackSerial
            property var beatTimesMs: testCase.grid(0, testCase.trackMs).map((beat) => beat.timeMs)
            property var calls: []
            property var loads: []
            // What the details pane asks for, set by the tests that show one.
            property var waveformFor: null
            property var beatTicksFor: null
            // The look the real player hands over with the data of the
            // library it has loaded (PlaybackController.waveformLook).
            readonly property string waveformLook: currentFormat === "engine" ? "engine" : "rekordbox-3band"
            function cuesOnGridTimeline(format, path, cues) { return cues; }
            // Quiet columns, a fifth of the height, 150 a second: the lines
            // behind them show above and below.
            property var detail: {
                const n = Math.floor(testCase.trackMs * 150 / 1000);
                const buffer = new ArrayBuffer(n * 3);
                const bytes = new Uint8Array(buffer);
                for (let i = 0; i < n * 3; i += 3) {
                    bytes[i] = 51;
                    bytes[i + 1] = 20;
                    bytes[i + 2] = 10;
                }
                return {columns: buffer, msPerColumn: 1000 / 150, startMs: 0};
            }
            signal seeked(real positionMs)
            signal trackChanged()
            // The player's own: empty until asked for, then (autoDetail)
            // handed over at once, or when a test sets it.
            property var detailWaveform: ({})
            property bool autoDetail: true
            property int detailRequests: 0
            property int detailReleases: 0
            function releaseDetailWaveform() { ++detailReleases; }
            property real beatMs: 500
            property bool noGrid: false
            property bool libraryBusy: false
            function requestDetailWaveform() {
                ++detailRequests;
                if (autoDetail) {
                    detailWaveform = Object.assign({look: waveformLook}, detail);
                }
            }
            function beatTicksAt(durationMs, widthPx) {
                return noGrid ? [] : BeatGridTicks.layout(testCase.grid(0, durationMs, beatMs), durationMs, widthPx).ticks;
            }
            // Another track loaded, as the queue moving on does it.
            signal trackAboutToChange()
            function changeTrack(newTitle, newArtist, newBeatMs, newDetail) {
                trackAboutToChange();
                title = newTitle;
                artist = newArtist;
                beatMs = newBeatMs;
                beatTimesMs = testCase.grid(0, duration, newBeatMs).map((beat) => beat.timeMs);
                position = 0;
                detail = newDetail;
                detailWaveform = ({});
                ++trackSerial;
                trackChanged();
            }
            function load(format, libraryPath, sourceId, filePath, title, artist, artworkPath, cues,
                          fallbackArtworkPath, startPlaying) {
                loads.push({sourceId: sourceId, filePath: filePath, startPlaying: startPlaying});
                calls.push("load");
                hasTrack = true;
                currentFormat = format;
                currentLibraryPath = libraryPath;
                currentSourceId = sourceId;
                position = 0;
                playing = startPlaying !== false;
                ++trackSerial;
                trackChanged();
            }
            function togglePlay() { calls.push("togglePlay"); playing = !playing; }
            function play() { calls.push("play"); playing = true; }
            function pause() { calls.push("pause"); playing = false; }
            function stop() { calls.push("stop"); playing = false; hasTrack = false; }
            function seek(ms) { calls.push("seek"); position = ms; seeked(ms); }
        }
    }


    Component {
        id: popupComponent
        WaveformZoomPopup {}
    }

    function openPopup(player) {
        const popup = createTemporaryObject(popupComponent, testCase, {playbackController: player});
        verify(popup !== null);
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(testCase.Window.window);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        verify(mm !== null, "the strip exists");
        tryVerify(() => mm.known, 2000, "strip laid out");
        return popup;
    }
    function child(mm, name) {
        return findChild(mm, name);
    }

    function test_windowFollowsCenterAndZoom() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        const win = child(mm, "minimapWindow");
        const strip = child(mm, "minimapStrip");
        popup.attached = false;
        popup.manualMs = 100000;
        waitForPolish(testCase.Window.window);
        const startMs = 100000 - popup.lineX / popup.pxPerMs;
        const px = strip.width / testCase.trackMs;
        verify(Math.abs(win.x - startMs * px) <= 2, "window x " + win.x + " vs " + startMs * px);
        verify(Math.abs(win.width - popup.shownSpanMs * px) <= 3, "window width " + win.width + " vs " + popup.shownSpanMs * px);
        // Zoomed out the window grows.
        const before = win.width;
        popup.zoomBy(0.5, popup.lineX);
        waitForPolish(testCase.Window.window);
        verify(win.width > before, "wider after zooming out: " + win.width + " vs " + before);
        // Further on, further right.
        const x0 = win.x;
        popup.manualMs = 150000;
        waitForPolish(testCase.Window.window);
        verify(win.x > x0, "moved right");
    }

    function test_clickSeeks() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        const strip = child(mm, "minimapStrip");
        const x = strip.width / 4;
        mouseClick(strip, x, strip.height / 2);
        const want = testCase.trackMs / 4;
        verify(Math.abs(player.position - want) <= testCase.trackMs / strip.width + 1, "seeked to " + player.position + " not " + want);
        compare(popup.attached, true, "still following");
        // Drag: the window follows live, one seek on release, at the release point.
        const seeks = () => player.calls.filter((c) => c === "seek").length;
        const before = seeks();
        mousePress(strip, strip.width / 2, 10);
        mouseMove(strip, strip.width * 0.6, 10);
        mouseMove(strip, strip.width * 0.7, 10);
        compare(seeks(), before, "no seek while dragging");
        const inner = child(mm, "minimapStrip").children.find((c) => c.overview === true);
        verify(inner !== undefined, "the overview waveform");
        verify(Math.abs(inner.progress - 0.7) <= 0.01, "its playhead follows the drag: " + inner.progress);
        const win = child(mm, "minimapWindow");
        verify(Math.abs(win.x - (testCase.trackMs * 0.7 - popup.lineX / popup.pxPerMs) * strip.width / testCase.trackMs) <= 3,
               "window moves live: " + win.x);
        mouseMove(strip, strip.width * 3 / 4, 10);
        mouseRelease(strip, strip.width * 3 / 4, 10);
        compare(seeks(), before + 1, "exactly one seek on release");
        verify(Math.abs(player.position - testCase.trackMs * 3 / 4) <= testCase.trackMs / strip.width + 1,
               "dragged to " + player.position);
        // A scrolled-away view follows again after a seek.
        popup.detach();
        mouseClick(strip, x, 10);
        compare(popup.attached, true, "seek takes hold again");
    }

    function test_cueMarksAndNumbers() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.cues = [{kind: "hot", hotCueNumber: 1, positionMs: 60000, color: "#ff0000", isLoop: false},
                       {kind: "hot", hotCueNumber: 3, positionMs: 180000, color: "#00ff00", isLoop: false},
                       {kind: "memory", positionMs: 100000}];
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        const strip = child(mm, "minimapStrip");
        const marks = [];
        // The Repeater's items are direct children of the strip.
        tryVerify(() => {
            marks.length = 0;
            for (let i = 0; i < strip.children.length; ++i) {
                if (strip.children[i].objectName === "minimapCue") marks.push(strip.children[i]);
            }
            return marks.length === 2;
        }, 2000, "two hot marks, no memory cue");
        marks.sort((a, b) => a.x - b.x);
        // As the flags and the pads under them have it.
        const shown = (mark) => mark.children[1].children[0].text;
        compare(shown(marks[0]), "1");
        compare(String(marks[0].children[0].color), "#ff0000");
        compare(String(marks[1].children[0].color), "#00ff00");
        compare(shown(marks[1]), "3");
        verify(Math.abs(marks[0].x - 60000 / testCase.trackMs * strip.width) <= 2, "1 at " + marks[0].x);
        verify(Math.abs(marks[1].x - 180000 / testCase.trackMs * strip.width) <= 2, "3 at " + marks[1].x);
    }

    function test_detachedViewKeepsRealPosition() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.position = 61000;
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        popup.attached = false;
        popup.manualMs = 200000;
        waitForPolish(testCase.Window.window);
        compare(child(mm, "minimapPlayedTime").text, "1:01", "played time is the player's");
        const strip = child(mm, "minimapStrip");
        verify(Math.abs(child(mm, "minimapPlayed").width - 61000 / testCase.trackMs * strip.width) <= 1, "tint too");
    }

    function test_edgeAndKeys() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.position = 100000;
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        const strip = child(mm, "minimapStrip");
        mouseClick(strip, strip.width - 0.5, 10);
        verify(player.position < testCase.trackMs, "right edge stays inside the track: " + player.position);
        mousePress(strip, strip.width / 2, 10);
        mouseMove(strip, strip.width + 20, 10);
        mouseRelease(strip, strip.width + 20, 10);
        verify(player.position <= testCase.trackMs - 1, "released past the edge: " + player.position);
        verify(player.position > testCase.trackMs * 0.9, "and at the end: " + player.position);
        player.position = 100000;
        strip.forceActiveFocus();
        keyClick(Qt.Key_Right);
        compare(player.position, 105000);
        keyClick(Qt.Key_Left, Qt.ShiftModifier);
        compare(player.position, 75000);
    }

    function test_viewOnlySideUsesItsOwnWaveform() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const track = {format: "rekordbox", libraryPath: "/fixture/PIONEER", sourceId: "7", filePath: "/x.mp3"};
        const mine = [{low: 1, mid: 1, high: 1, height: 1}];
        const theirs = [{low: 0.1, mid: 0.1, high: 0.1, height: 0.1}, {low: 0.2, mid: 0.2, high: 0.2, height: 0.2}];
        player.waveform = mine;
        popup.sides = [{label: "Seabass", available: true, track: track},
                       {label: "Original", viewOnly: true, available: true, track: track, look: "rekordbox-blue",
                        waveform: theirs}];
        popup.chooseSide(1);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        compare(mm.waveform.length, 2, "the viewed side's own overview");
        compare(mm.waveform, theirs);
        compare(mm.look, "rekordbox-blue", "a side's own overview keeps its look");
        popup.chooseSide(0);
        compare(mm.waveform.length, 1, "back to the player's");
    }

    // The pane's "Original" side has no overview of its own: the strip
    // shows the player's, in the player's look.
    function test_viewOnlySideWithoutWaveformFallsBack() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const track = {format: "rekordbox", libraryPath: "/fixture/PIONEER", sourceId: "7", filePath: "/x.mp3"};
        const mine = [{low: 1, mid: 1, high: 1, height: 1}, {low: 1, mid: 1, high: 1, height: 1}, {low: 1, mid: 1, high: 1, height: 1}];
        player.waveform = mine;
        popup.sides = [{label: "Seabass", available: true, track: track},
                       {label: "Original", viewOnly: true, available: true, track: track, look: "rekordbox-blue"}];
        popup.chooseSide(1);
        compare(popup.viewingSide, 1);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        compare(mm.waveform.length, 3, "the player's overview stands in");
        compare(mm.look, "rekordbox-3band", "and its look, not the side's");
    }

    // Both: the strip takes cues and look from the side the player has.
    function test_bothTakesLoadedSide() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const other = {format: "engine", libraryPath: "/fixture/Engine Library", sourceId: "9", filePath: "/x.mp3"};
        const mine = {format: "rekordbox", libraryPath: "/fixture/PIONEER", sourceId: "7", filePath: "/x.mp3"};
        popup.sides = [{label: "Other", available: true, track: other, look: "engine"},
                       {label: "Seabass", available: true, track: mine, look: "rekordbox-blue"}];
        popup.wantBoth = true;
        tryCompare(popup, "showingBoth", true);
        compare(popup.loadedSide, 1);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        compare(mm.cues.length, 1, "the loaded side's cues");
        verify(mm.look !== "engine", "not the other side's look: " + mm.look);
        compare(mm.look, popup.lanes[1].look);
    }

    // Both first, then Engine only, with a track Engine has no overview of
    // (it keeps none until Engine OS has loaded the track): the strip must
    // not be left empty, it draws the columns the zoomed view draws.
    function test_bothThenEngineOnlyWithoutOverview() {
        const player = createTemporaryObject(fakePlayer, testCase);
        const popup = openPopup(player);
        const engine = {format: "engine", libraryPath: "/fixture/Engine Library", sourceId: "9", filePath: "/x.mp3"};
        const rekordbox = {format: "rekordbox", libraryPath: "/fixture/PIONEER", sourceId: "7", filePath: "/x.mp3"};
        popup.sides = [{label: "rekordbox", available: true, track: rekordbox, look: "rekordbox-3band"},
                       {label: "Engine DJ", available: true, track: engine, look: "engine"}];
        popup.wantBoth = true;
        tryCompare(popup, "showingBoth", true);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        popup.chooseSide(1);
        tryCompare(popup, "loadedSide", 1);
        compare(popup.showingBoth, false);
        compare(player.waveform.length, 0, "the player has no overview of Engine's copy");
        tryVerify(() => popup.hasDetail, 2000, "the zoomed view has its columns");
        verify(mm.columns !== undefined && mm.columns !== null, "the strip is handed the columns");
        verify(mm.columns.byteLength >= 3, "columns, not an empty buffer");
        fuzzyCompare(mm.columnMs, popup.detail.msPerColumn, 0.001, "on the zoom's timeline");
        verify(mm.columnMs > 0);
        compare(mm.columnStartMs, popup.detail.startMs || 0);
        const strip = findChild(mm, "minimapStrip");
        const view = strip.children.find(c => c.overview === true);
        verify(view, "the strip's overview view");
        verify(view.hasWaveform, "it has something to draw");
        verify(view.drawsBars, "and draws it");
        compare(mm.look, "engine");
    }

    function test_timesAndPlayedTint() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.position = 61000;
        const popup = openPopup(player);
        const mm = findChild(popup.contentItem, "waveformMinimap");
        compare(child(mm, "minimapPlayedTime").text, "1:01");
        compare(child(mm, "minimapLeftTime").text, "-2:59");
        const strip = child(mm, "minimapStrip");
        const played = child(mm, "minimapPlayed");
        verify(Math.abs(played.width - 61000 / testCase.trackMs * strip.width) <= 1, "played tint width " + played.width);
        compare(strip.Accessible.name, "Track overview");
    }

    // #496: a short tick on the strip's foot every 15 s, 30 s, 1, 2, 5
    // minutes or more after the length and the width, its time centred
    // under it on the line below, between the time played and the time left
    // (no new row). Three labels' widths at least between two times; a time
    // too close to either end time is left out, its tick is not. Nothing is
    // made again while the track plays. Each width in each look, with a
    // picture of it.
    function test_timeMarks_data() {
        const out = [];
        for (const look of ["rekordbox-3band", "rekordbox-blue", "engine"]) {
            out.push({tag: look + " normal", look: look, width: 0, suffix: ""});
            out.push({tag: look + " narrow", look: look, width: 600, suffix: "-narrow"});
        }
        return out;
    }
    function itemsNamed(parent, name) {
        const out = [];
        for (const c of parent.children) {
            if (c.objectName === name) {
                out.push(c);
            }
        }
        return out.sort((a, b) => a.x - b.x);
    }
    function test_timeMarks(data) {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.currentFormat = data.look === "engine" ? "engine" : "rekordbox";
        player.position = 90000;
        const wave = [];
        for (let i = 0; i < 400; ++i) {
            wave.push({low: 0.3 + 0.3 * Math.abs(Math.sin(i / 17)), mid: 0.3, high: 0.2,
                       height: 0.3 + 0.5 * Math.abs(Math.sin(i / 9))});
        }
        player.waveform = wave;
        const popup = openPopup(player);
        if (data.width > 0) {
            popup.width = data.width;
        }
        const mm = findChild(popup.contentItem, "waveformMinimap");
        mm.look = data.look;
        const strip = child(mm, "minimapStrip");
        const played = child(mm, "minimapPlayedTime");
        const left = child(mm, "minimapLeftTime");
        const row = played.parent;
        const heightBefore = mm.implicitHeight;
        waitForPolish(testCase.Window.window);
        tryVerify(() => mm.timeMarks.length > 0, 2000, "marks are laid out");
        verify(mm.timeMarkStepsMs.indexOf(mm.timeMarkStepMs) >= 0, "a step of the list: " + mm.timeMarkStepMs);

        // A tick at every step, over the strip's foot and below its edge.
        const ticks = itemsNamed(mm, "minimapTimeTick");
        compare(ticks.length, Math.ceil(testCase.trackMs / mm.timeMarkStepMs) - 1, "a tick at every step");
        ticks.forEach((tick, i) => {
            compare(tick.ms, (i + 1) * mm.timeMarkStepMs, "every step");
            verify(Math.abs(tick.x - strip.x - tick.ms * mm.pxPerMs) <= 1, "the tick at its time");
            verify(tick.y < strip.y + strip.height && tick.y + tick.height > strip.y + strip.height,
                   "the tick crosses the strip's edge");
        });

        // The times, centred under their ticks, on the line with the end
        // times, two labels' widths apart at least, clear of the end times.
        const labels = itemsNamed(row, "minimapTimeMarkLabel");
        verify(labels.length > 0, "some times are shown");
        compare(mm.implicitHeight, heightBefore, "no new row");
        const widest = mm.timeMarkLabelWidth;
        labels.forEach((label, i) => {
            const tick = ticks.find((t) => t.ms === label.ms);
            verify(tick !== undefined, label.text + " has its tick");
            compare(label.text, Theme.trackTime(label.ms));
            verify(Math.abs(label.x + label.width / 2 - (tick.x - strip.x)) <= 1, label.text + " centred under its tick");
            verify(label.x >= mm.playedTextRoom && label.x >= played.x + played.width, label.text + " clear of the played time");
            verify(label.x + label.width <= row.width - mm.leftTextRoom && label.x + label.width <= left.x,
                   label.text + " clear of the remaining time");
            if (i > 0) {
                const prev = labels[i - 1];
                verify(label.x - (prev.x + prev.width) >= 3 * widest - 1,
                       prev.text + " and " + label.text + " three labels apart");
            }
        });
        if (data.width === 0) {
            compare(mm.timeMarkStepMs, 30000, "every 30 s on the 4 minute track at full width");
            verify(labels.some((m) => m.text === "2:00"), "2:00 is shown: " + labels.map((m) => m.text));
        } else {
            verify(mm.timeMarkStepMs > 30000, "a coarser step when narrow: " + mm.timeMarkStepMs);
        }

        // Playing moves the tint and the end times, not the marks.
        player.position = 150000;
        player.position = 151000;
        waitForRendering(popup.contentItem);
        const ticksAfter = itemsNamed(mm, "minimapTimeTick");
        const labelsAfter = itemsNamed(row, "minimapTimeMarkLabel");
        verify(ticksAfter.length === ticks.length && ticksAfter.every((t) => ticks.indexOf(t) >= 0),
               "the ticks are not made again while it plays");
        verify(labelsAfter.length === labels.length && labelsAfter.every((l) => labels.indexOf(l) >= 0),
               "nor the times");

        waitForRendering(popup.contentItem);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            // The window, with where the strip is in the name's log line,
            // as a popup's own item does not grab on its own.
            const at = mm.mapToItem(null, 0, 0);
            console.log("time marks picture " + data.look + data.suffix + ": strip at " + Math.round(at.x) + ","
                        + Math.round(at.y) + " size " + Math.round(mm.width) + "x" + Math.round(mm.height));
            grabImage(testCase).save(screenshotDir + "/waveform-time-marks-" + data.look + data.suffix + ".png");
        }
    }

    // A track of ten minutes and more: the played time grows at 10:00, and
    // no time comes near where it will reach.
    function test_timeMarksKeepClearOfAWiderPlayedTime() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.duration = 725000;
        player.position = 5000;
        const popup = openPopup(player);
        popup.width = 700;
        const mm = findChild(popup.contentItem, "waveformMinimap");
        waitForPolish(testCase.Window.window);
        tryVerify(() => mm.timeMarks.length > 0, 2000);
        const played = child(mm, "minimapPlayedTime");
        compare(played.text, "0:05");
        const labels = itemsNamed(played.parent, "minimapTimeMarkLabel");
        verify(labels.length > 0);
        const metrics = Qt.createQmlObject("import QtQuick; TextMetrics {}", testCase);
        metrics.font = played.font;
        metrics.text = "10:00";
        verify(mm.playedTextRoom >= metrics.advanceWidth - 0.5, "room kept for 10:00: " + mm.playedTextRoom);
        verify(labels[0].x >= metrics.advanceWidth, "the first time clear of a played 10:00: " + labels[0].x);
        metrics.destroy();
    }

    function test_screenshot() {
        const player = createTemporaryObject(fakePlayer, testCase);
        player.position = 90000;
        player.cues = [{kind: "hot", hotCueNumber: 1, positionMs: 30000, color: "#ff3030", isLoop: false},
                       {kind: "hot", hotCueNumber: 2, positionMs: 120000, color: "#30c0ff", isLoop: false}];
        const wave = [];
        for (let i = 0; i < 400; ++i) {
            wave.push({low: 0.3 + 0.3 * Math.abs(Math.sin(i / 17)), mid: 0.3, high: 0.2, height: 0.3 + 0.5 * Math.abs(Math.sin(i / 9))});
        }
        player.waveform = wave;
        const popup = openPopup(player);
        verify(findChild(popup.contentItem, "minimapStrip") !== null, "the strip is there");
        wait(300);
        verify(popup.opened);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(popup.contentItem).save(screenshotDir + "/waveform-minimap.png");
        }
    }
}
